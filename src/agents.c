/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fred.agents: limits, balances and usage of the AI coding agents. The
 * collectors, installed beside this program, write one record each; the
 * panel shows them. It keeps the records, settings and calls it had inside
 * tam-dock.
 *
 * At rest one timer waits for the next collection and the kernel reports a
 * changed record. */
#include "agents.h"
#include "applet.h"
#include "forecast-io.h"
#include "text.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>

#include <atom/loop.h>

#define AGENTS_ID "fred.agents"
#define AGENTS_GLYPH "\xf3\xb1\x9a\xa3"

enum {
    OUTPUT_LIMIT = 65536,
    UPDATE_TIMEOUT_MS = 60000,
    RETRY_DELAY_MS = 30000,
    PANEL_TICK_MS = 30000,
    DEFAULT_REFRESH_SEC = 900,
    MIN_REFRESH_SEC = 30,
    MAX_REFRESH_SEC = 7 * 24 * 3600,
    PANEL_WIDTH = 560,
    DETAILS_FALLBACK_WIDTH = 380,
    RAIL_WIDTH = 152,
    RAIL_ROW_H = 44,
    RAIL_KEY_H = 104,
    RAIL_MAX_DOTS = 16,
    RAIL_DOT_COLS = 3,
};

#define RAIL_UNSET SIZE_MAX

enum update_kind { UPDATE_NONE = 0, UPDATE_LIMITS, UPDATE_NORMAL, UPDATE_FORCE };

struct panel_view {
    atom_widget *root;
    atom_widget *win;
    atom_widget *close_btn;
    atom_widget *main_row;
    atom_widget *rail_slot;
    atom_widget *rail_scroller;
    atom_widget *rail;
    atom_widget *rail_sep;
    atom_widget *details_host;
    atom_widget *details;
    atom_widget *details_scroller;
    atom_widget *refresh_btn;
    atom_widget *footer_slot;
    atom_widget *footer;
    atom_widget *footer_version;
    int anticipated_h;
    bool rail_focused;
    size_t rail_hover;
    size_t rail_rows_count;
    bool rail_pointed;
    int rail_x, rail_y;
    int rail_from_x, rail_from_y;
    size_t rail_from;
    atom_widget *rail_pressed;
    size_t rail_pressed_at;
    int tick_timer;
};

struct meter_spec {
    double ratio;
    bool alarming;
    bool bright;
};

static bool started, offline;
static int refresh_interval_sec = DEFAULT_REFRESH_SEC;
static tam_exec_proc_t *update_job;
static int due_timer, retry_timer;
static enum update_kind pending_update;
static tam_watch_t *watcher;

static char *usage_dir;
static char *selected_id;
static tam_vec_t records = {.elem_size = sizeof(struct local_record *)};
static tam_vec_t providers = {.elem_size = sizeof(struct provider *)};
static tam_jtree *disabled; /* a member for each provider that is off */

static struct sync_settings sync_config;
static const char *sync_status;
static tam_jtree *aggregate_data;
static bool sync_dirty;

static struct panel_view *open_panel;

static void render_panel(void);
static void sync_refresh_button(struct panel_view *view);
static void run_update(enum update_kind kind, const char *const *only_ids);
static void agents_refresh(void);
static void agents_next(void);
static void agents_launch(void);

static struct local_record *record_at(size_t i) {
    return *TAM_VEC_GET(&records, struct local_record *, i);
}

static struct provider *provider_at(size_t i) {
    return *TAM_VEC_GET(&providers, struct provider *, i);
}

static bool provider_enabled(const char *id) {
    return tam_jtree_object_get(disabled, id) == NULL;
}

static bool sync_configured(void) {
    return sync_config.enabled && sync_config.dir != NULL && *sync_config.dir != '\0';
}

static const struct provider *selected_provider(size_t *index_out) {
    size_t index = 0;
    for (size_t i = 0; selected_id != NULL && i < providers.len; i++) {
        if (strcmp(provider_at(i)->id, selected_id) == 0) {
            index = i;
            break;
        }
    }
    if (index_out != NULL) {
        *index_out = index;
    }
    return providers.len > 0 ? provider_at(index) : NULL;
}

/* Tell the dock what the bar shows: icon only, coloured by average remaining
 * tokens across tracked agents; hidden until there is an agent. */
static void publish(void) {
    if (started) {
        double avg = 0.0;
        size_t count = 0;
        char color[8] = "";
        const bool has_avg = aggregate_remaining_pct(&providers, &avg, &count);
        if (has_avg) {
            remaining_color_hex(avg, color);
        }
        const char *style = has_avg && avg < 20.0 ? "alert" : "normal";
        applet_item_colored(AGENTS_GLYPH, "", style, providers.len > 0,
            has_avg ? color : NULL);
    }
}

/* ---------------- State rebuild & updater ---------------- */

static bool retry_timer_fired(void *unused) {
    (void)unused;
    retry_timer = 0;
    const char **ids = calloc(records.len + 1, sizeof *ids);
    size_t n = 0;
    for (size_t i = 0; ids != NULL && i < records.len; i++) {
        const struct local_record *r = record_at(i);
        if (json_flag(r->doc, "retryAdvised", false) && provider_enabled(r->id)) {
            ids[n++] = r->id;
        }
    }
    if (n > 0) {
        run_update(UPDATE_LIMITS, ids);
    }
    free(ids);
    return false;
}

static void schedule_limits_retry(void) {
    bool advising = false;
    for (size_t i = 0; !advising && i < records.len; i++) {
        const struct local_record *r = record_at(i);
        advising = json_flag(r->doc, "retryAdvised", false) && provider_enabled(r->id);
    }
    applet_timer_stop(&retry_timer);
    if (advising && started && !offline) {
        applet_timer_set(&retry_timer, RETRY_DELAY_MS, retry_timer_fired);
    }
}

static void add_provider(struct provider *p) {
    if (p != NULL && provider_has_data(p)) {
        TAM_VEC_PUSH(&providers, struct provider *, p);
    } else {
        provider_free(p);
    }
}

static void clear_providers(void) {
    for (size_t i = 0; i < providers.len; i++) {
        provider_free(provider_at(i));
    }
    tam_vec_clear(&providers);
}

static int compare_ids(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void rebuild_providers(void) {
    if (sync_dirty) {
        sync_dirty = false;
        sync_run(&sync_config, &records, disabled, &aggregate_data, &sync_status);
    }
    const int64_t now = wall_ms();
    clear_providers();
    tam_jtree *seen = tam_jtree_new_object();
    tam_jtree *merged = sync_configured() ?
        tam_jtree_object_get(aggregate_data, "providers") : NULL;
    const int devices = (int)json_i64(aggregate_data, "deviceCount");

    for (size_t i = 0; i < records.len; i++) {
        const struct local_record *r = record_at(i);
        tam_jtree_object_add(seen, r->id, tam_jtree_new_boolean(true));
        if (provider_enabled(r->id)) {
            tam_jtree *synced = tam_jtree_object_get(merged, r->id);
            const int count = (int)json_i64(synced, "deviceCount");
            add_provider(provider_build(r->doc, synced, count ? count : devices, now));
        }
    }

    /* Agents that only other computers have used follow, by name. */
    if (tam_jtree_is_type(merged, TAM_JTREE_OBJECT)) {
        tam_vec_t extra = TAM_VEC_INIT(const char *);
        tam_jtree_object_foreach(merged, id, stats) {
            (void)stats;
            if (tam_jtree_object_get(seen, id) == NULL && provider_enabled(id)) {
                TAM_VEC_PUSH(&extra, const char *, id);
            }
        }
        if (extra.len > 0) {
            qsort(extra.data, extra.len, extra.elem_size, compare_ids);
        }
        for (size_t i = 0; i < extra.len; i++) {
            const char *id = *TAM_VEC_GET(&extra, const char *, i);
            tam_jtree *stats = tam_jtree_object_get(merged, id);
            tam_jtree *stub = tam_jtree_new_object();
            tam_jtree_object_add(stub, "id", tam_jtree_new_string(id));
            tam_jtree_object_add(stub, "name",
                tam_jtree_new_string(tam_jtree_str(stats, "providerName", id)));
            const int count = (int)json_i64(stats, "deviceCount");
            add_provider(provider_build(stub, stats, count ? count : devices, now));
            tam_jtree_put(stub);
        }
        tam_vec_free(&extra);
    }
    tam_jtree_put(seen);

    if (open_panel != NULL) {
        open_panel->anticipated_h = 0;
    }
    render_panel();
    publish();
}

static bool rescan_usage_dir(void) {
    const bool changed = records_rescan(&records, usage_dir);
    if (changed) {
        sync_dirty = true;
        schedule_limits_retry();
    }
    return changed;
}

static void usage_changed(int id, unsigned what, void *unused) {
    (void)id;
    (void)what;
    (void)unused;
    if (rescan_usage_dir()) {
        rebuild_providers();
    }
}

static void update_done(tam_exec_result_t *result, void *unused) {
    (void)result;
    (void)unused;
    CLEAR(&update_job, tam_exec_finish);
    if (rescan_usage_dir() || sync_dirty) {
        rebuild_providers();
    }
    if (pending_update != UPDATE_NONE) {
        const enum update_kind next = pending_update;
        pending_update = UPDATE_NONE;
        run_update(next, NULL);
    }
    sync_refresh_button(open_panel);
}

/* One collection at a time; only_ids is NULL-terminated, or NULL for all. */
static void run_update(enum update_kind kind, const char *const *only_ids) {
    if (offline || !started) {
        return;
    }
    if (update_job != NULL) {
        if (kind == UPDATE_FORCE || pending_update == UPDATE_NONE) {
            pending_update = kind;
        }
        return;
    }
    OWNED char *helper = tam_plugin_helper(AGENTS_ID, "bin/tam-agent-usage-update");
    static const char *const env_keys[] = {
        "HOME", "TZ", "LANG", "LC_ALL",
        "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME", "XDG_DATA_HOME",
        "XDG_RUNTIME_DIR", "DBUS_SESSION_BUS_ADDRESS",
        "CLAUDE_CONFIG_DIR", "CODEX_HOME", NULL
    };
    char **env = helper != NULL ? tam_env_closed(env_keys) : NULL;
    if (env == NULL) {
        return;
    }
    tam_vec_t argv = TAM_VEC_INIT(const char *);
    for (size_t i = 0; env[i] != NULL; i++) {
        TAM_VEC_PUSH(&argv, const char *, env[i]);
    }
    TAM_VEC_PUSH(&argv, const char *, helper);
    if (kind == UPDATE_FORCE) {
        TAM_VEC_PUSH(&argv, const char *, "--force");
    } else if (kind == UPDATE_LIMITS) {
        TAM_VEC_PUSH(&argv, const char *, "--limits-only");
    }
    if (disabled != NULL) {
        tam_jtree_object_foreach(disabled, id, off) {
            (void)off;
            TAM_VEC_PUSH(&argv, const char *, "--except");
            TAM_VEC_PUSH(&argv, const char *, id);
        }
    }
    for (size_t i = 0; only_ids != NULL && only_ids[i] != NULL; i++) {
        TAM_VEC_PUSH(&argv, const char *, only_ids[i]);
    }
    TAM_VEC_PUSH(&argv, const char *, NULL);

    const tam_exec_opts_t opts = {.timeout_ms = UPDATE_TIMEOUT_MS, .max_output = OUTPUT_LIMIT};
    update_job = tam_exec_start(atom_main_loop(), argv.data, &opts, update_done, NULL);
    tam_vec_free(&argv);
    tam_env_free(env);
    sync_refresh_button(open_panel);
}

static bool due_fired(void *unused);

static void schedule_update(void) {
    applet_timer_set(&due_timer, (uint64_t)refresh_interval_sec * 1000, due_fired);
}

static bool due_fired(void *unused) {
    (void)unused;
    due_timer = 0;
    run_update(UPDATE_NORMAL, NULL);
    schedule_update();
    return false;
}

/* ---------------- Panel UI ---------------- */

static void draw_meter(atom_widget *canvas, struct atom_surface *s,
    struct atom_rect area, void *data)
{
    const struct meter_spec *m = data;
    int radius = MAX(1, area.h / 2);
    atom_color bg = atom_widget_color(canvas, "surface");
    atom_color fg = atom_widget_color(canvas, m->alarming ? "danger" : "fg");
    atom_color track = atom_color_mix(bg, fg, 36);
    atom_color fill = m->alarming ? fg : (m->bright ? fg : atom_color_mix(bg, fg, 145));
    atom_draw_rrect(s, area, radius, track);
    int w = (int)llround(CLAMP(m->ratio, 0.0, 1.0) * (double)area.w);
    if (w > 0) {
        struct atom_rect filled = { area.x, area.y, w, area.h };
        atom_draw_rrect(s, filled, radius, fill);
    }
}

static void free_meter(atom_widget *widget, void *data)
{
    (void)widget;
    free(data);
}

static atom_widget *meter_add(atom_widget *parent, double ratio, bool alarming,
    bool bright, int height)
{
    struct meter_spec *spec = calloc(1, sizeof *spec);
    if (!spec)
        return NULL;
    spec->ratio = ratio;
    spec->alarming = alarming;
    spec->bright = bright;
    atom_widget *canvas = atom_canvas_add(parent, draw_meter, spec);
    if (!canvas || atom_on(canvas, ATOM_DESTROY, free_meter, spec) != 0) {
        atom_del(canvas);
        free(spec);
        return NULL;
    }
    atom_min_size(canvas, 40, height);
    atom_expand(canvas, 1, 0);
    return canvas;
}

static void show_rail_row(const struct panel_view *view, size_t index)
{
    if (view && view->rail_scroller && index < providers.len) {
        atom_scroller_region_show(view->rail_scroller, 0,
            (int)index * RAIL_ROW_H, 1, RAIL_ROW_H);
    }
}

static void select_provider_index(int index, bool reveal_rail)
{
    if (!providers.len)
        return;
    int n = (int)providers.len;
    int wrapped = ((index % n) + n) % n;
    struct provider *p = provider_at((size_t)wrapped);
    if (same_text(selected_id, p->id)) {
        if (reveal_rail)
            show_rail_row(open_panel, (size_t)wrapped);
        return;
    }
    free(selected_id);
    selected_id = strdup(p->id);
    render_panel();
    if (reveal_rail)
        show_rail_row(open_panel, (size_t)wrapped);
    publish();
}

static atom_color limit_dot_color(atom_widget *w, const struct limit_window *lim)
{
    char hex[8];
    atom_color c = 0;
    if (lim && isfinite(lim->percent)) {
        double rem = CLAMP(1.0 - lim->percent, 0.0, 1.0) * 100.0;
        remaining_color_hex(rem, hex);
        if (atom_color_parse(hex, &c))
            return c;
    }
    return atom_widget_color(w, "muted");
}

struct rail_dot {
    atom_color color;
    int col; /* 0: <1 day, 1: week, 2: month / other */
};

static int rail_dot_col(enum limit_period period)
{
    if (period == LIMIT_PERIOD_SHORT)
        return 0;
    if (period == LIMIT_PERIOD_WEEKLY)
        return 1;
    return 2;
}

static size_t rail_provider_dots(atom_widget *w, const struct provider *p,
    struct rail_dot *out, size_t cap)
{
    size_t n = 0;
    if (p) {
        for (size_t i = 0; i < p->limits.len && n < cap; i++) {
            const struct limit_window *lim =
                TAM_VEC_GET(&p->limits, struct limit_window, i);
            if (isfinite(lim->percent)) {
                out[n].color = limit_dot_color(w, lim);
                out[n].col = rail_dot_col(lim->period);
                n++;
            }
        }
    }
    if (n == 0 && cap > 0) {
        out[n].color = provider_balance_alarming(p) ?
            atom_widget_color(w, "danger") :
            atom_widget_color(w, "muted");
        out[n].col = 0;
        n++;
    }
    return n;
}

static void rail_col_slots(const tam_vec_t *list, size_t slots[RAIL_DOT_COLS])
{
    for (int c = 0; c < RAIL_DOT_COLS; c++)
        slots[c] = 1;
    for (size_t i = 0; list && i < list->len; i++) {
        const struct provider *p = *TAM_VEC_GET(list, struct provider *, i);
        size_t counts[RAIL_DOT_COLS] = {0};
        for (size_t j = 0; p && j < p->limits.len; j++) {
            const struct limit_window *lim =
                TAM_VEC_GET(&p->limits, struct limit_window, j);
            if (isfinite(lim->percent))
                counts[rail_dot_col(lim->period)]++;
        }
        for (int c = 0; c < RAIL_DOT_COLS; c++) {
            if (counts[c] > slots[c])
                slots[c] = counts[c];
        }
    }
}

static void draw_rail_key(atom_widget *w, struct atom_surface *s,
    struct atom_rect area, int pad, float dot_r,
    const float col_x[RAIL_DOT_COLS], const float col_w[RAIL_DOT_COLS])
{
    int key_y = area.y + atom_widget_px(w, (int)providers.len * RAIL_ROW_H);
    int key_h = atom_widget_px(w, RAIL_KEY_H);
    struct atom_rect key_r = { area.x, key_y, area.w, key_h };
    if (atom_rect_empty(atom_rect_intersect(key_r, s->clip)))
        return;
    struct atom_font *key_font = atom_widget_font(w, ATOM_FONT_SANS, 11);
    if (!key_font)
        return;

    static const char *const labels[RAIL_DOT_COLS] = {
        "< 1 day", "Weekly", "Monthly"
    };
    int text_x = area.x + pad;
    int right_x = area.x + area.w - pad;
    int line_w = MAX(1, atom_widget_px(w, 1));
    int bar_y = key_y + atom_widget_px(w, 8);
    int tick = atom_widget_px(w, 6);
    int lbl_gap = atom_widget_px(w, 4);
    int row_step = key_font->line_h + atom_widget_px(w, 2);

    atom_color muted = atom_widget_color(w, "muted");
    atom_color surface = atom_widget_color(w, "surface");
    atom_color line_c = atom_color_mix(surface, muted, 165);

    int stem_x[RAIL_DOT_COLS];
    int max_lbl_w = 0;
    for (int c = 0; c < RAIL_DOT_COLS; c++) {
        stem_x[c] = text_x + (int)llroundf(col_x[c] + dot_r) - line_w / 2;
        int lw = atom_text_width(key_font, labels[c], strlen(labels[c]));
        if (lw > max_lbl_w)
            max_lbl_w = lw;
        int bx = text_x + (int)llroundf(col_x[c]);
        int bw = (int)llroundf(col_w[c]);
        if (bx < right_x && bw > 0) {
            if (bx + bw > right_x)
                bw = right_x - bx;
            atom_draw_fill(s, (struct atom_rect){ bx, bar_y, bw, line_w }, line_c);
        }
    }

    int base_lx = right_x - max_lbl_w;
    int min_lx = stem_x[RAIL_DOT_COLS - 1] + tick + lbl_gap;
    if (base_lx < min_lx)
        base_lx = min_lx;

    int rows_y = bar_y + line_w + atom_widget_px(w, 4);
    for (int k = 0; k < RAIL_DOT_COLS; k++) {
        int c = RAIL_DOT_COLS - 1 - k;
        int row_y = rows_y + k * row_step;
        int elbow_y = row_y + key_font->ascent - key_font->ascent / 3;
        if (stem_x[c] < right_x) {
            atom_draw_fill(s, (struct atom_rect){
                stem_x[c], bar_y, line_w, elbow_y - bar_y + line_w
            }, line_c);
        }
        int lx = MAX(base_lx, stem_x[c] + tick + lbl_gap);
        int leader_w = (lx - lbl_gap) - stem_x[c];
        if (leader_w > 0 && stem_x[c] < right_x) {
            if (stem_x[c] + leader_w > right_x)
                leader_w = right_x - stem_x[c];
            atom_draw_fill(s, (struct atom_rect){
                stem_x[c], elbow_y, leader_w, line_w
            }, line_c);
        }
        if (lx < right_x) {
            atom_text_draw_fit(s, key_font, lx, row_y + key_font->ascent,
                labels[c], strlen(labels[c]), right_x - lx, muted);
        }
    }

    int cap_y = rows_y + RAIL_DOT_COLS * row_step + atom_widget_px(w, 4);
    if (text_x < right_x) {
        atom_text_draw_fit(s, key_font, text_x, cap_y + key_font->ascent,
            "Token limits", 12, right_x - text_x, line_c);
    }
}

static void draw_rail(atom_widget *w, struct atom_surface *s,
    struct atom_rect area, void *data)
{
    struct panel_view *view = data;
    if (!view || !providers.len)
        return;
    size_t active_idx = 0;
    selected_provider(&active_idx);
    int pad = atom_widget_px(w, 12);
    int corner = atom_widget_px(w, 4);
    int bar_w = MAX(2, atom_widget_px(w, 4));
    int bar_r = MAX(1, atom_widget_px(w, 2));
    float dot_r = (float)MAX(2, atom_widget_px(w, 4));
    int intra_gap = atom_widget_px(w, 4);
    int col_gap = atom_widget_px(w, 12);
    int row_gap = atom_widget_px(w, 5);
    int dot_d = (int)ceilf(dot_r * 2.0f);
    float dot_step = dot_r * 2.0f + (float)intra_gap;
    size_t col_slots[RAIL_DOT_COLS];
    rail_col_slots(&providers, col_slots);
    float col_x[RAIL_DOT_COLS], col_w[RAIL_DOT_COLS];
    for (int c = 0; c < RAIL_DOT_COLS; c++) {
        col_w[c] = (float)col_slots[c] * (dot_r * 2.0f) +
            (float)(col_slots[c] > 0 ? col_slots[c] - 1 : 0) * (float)intra_gap;
        col_x[c] = c == 0 ? 0.0f : col_x[c - 1] + col_w[c - 1] + (float)col_gap;
    }
    atom_color fg = atom_widget_color(w, "fg");
    atom_color raised = atom_widget_color(w, "raised");
    atom_color focus = atom_widget_color(w, "focus");
    atom_color card = atom_widget_color(w, "card");
    struct atom_font *font = atom_widget_font(w, ATOM_FONT_SANS, 13);
    if (!font)
        return;
    int content_h = font->line_h + row_gap + dot_d;

    for (size_t i = 0; i < providers.len; i++) {
        int y0 = atom_widget_px(w, (int)i * RAIL_ROW_H);
        int y1 = atom_widget_px(w, (int)(i + 1) * RAIL_ROW_H);
        struct atom_rect r = { area.x, area.y + y0, area.w, y1 - y0 };
        if (atom_rect_empty(atom_rect_intersect(r, s->clip)))
            continue;
        bool active = i == active_idx;
        bool hovered = i == view->rail_hover;
        if (active) {
            atom_color fill = view->rail_focused ?
                atom_color_mix(raised, focus, 56) : raised;
            atom_draw_rrect(s, r, corner, fill);
            atom_draw_rrect(s, (struct atom_rect){ r.x, r.y, bar_w, r.h },
                bar_r, focus);
        } else if (hovered) {
            atom_draw_rrect(s, r, corner, card);
        }
        const struct provider *p = provider_at(i);
        int top_y = r.y + (r.h - content_h) / 2;
        int text_x = r.x + pad;
        int text_w = r.x + r.w - pad - text_x;
        if (text_w > 0 && p->name && *p->name) {
            int baseline = top_y + font->ascent;
            atom_text_draw_fit(s, font, text_x, baseline,
                p->name, strlen(p->name), text_w, fg);
        }
        struct rail_dot dots[RAIL_MAX_DOTS];
        size_t dot_count = rail_provider_dots(w, p, dots, RAIL_MAX_DOTS);
        float dot_cy = (float)(top_y + font->line_h + row_gap) + dot_r;
        float max_x = (float)(r.x + r.w - pad);
        size_t seen[RAIL_DOT_COLS] = {0};
        for (size_t d = 0; d < dot_count; d++) {
            int col = dots[d].col;
            size_t slot = seen[col]++;
            float dot_cx = (float)text_x + col_x[col] + dot_r + (float)slot * dot_step;
            if (dot_cx + dot_r > max_x)
                continue;
            atom_draw_disc(s, dot_cx, dot_cy, dot_r, dots[d].color);
        }
    }
    draw_rail_key(w, s, area, pad, dot_r, col_x, col_w);
}

static size_t rail_hit(atom_widget *w, const struct atom_canvas_input *in)
{
    struct atom_rect area = atom_geometry(w);
    if (in->x < 0 || in->y < 0 || in->x >= area.w || in->y >= area.h)
        return RAIL_UNSET;
    int row_h = MAX(1, atom_widget_px(w, RAIL_ROW_H));
    size_t i = (size_t)(in->y / row_h);
    return i < providers.len ? i : RAIL_UNSET;
}

/* The pointer is heading diagonally from the active rail row toward the
 * details pane: at least 2 across for every 5 up or down, and not moving back
 * left. Rows crossed on the way do not switch the displayed agent. */
static bool rail_heading_right(const struct panel_view *view,
    const struct atom_canvas_input *in, bool back, size_t active_idx)
{
    if (back || view->rail_from != active_idx)
        return false;
    return (in->x - view->rail_from_x) * 5 >= abs(in->y - view->rail_from_y) * 2;
}

static void rail_point(struct panel_view *view,
    const struct atom_canvas_input *in, size_t at)
{
    if (in->type != ATOM_CANVAS_MOTION) {
        view->rail_pointed = false;
        view->rail_from = RAIL_UNSET;
        return;
    }
    bool moved = view->rail_pointed &&
        (in->x != view->rail_x || in->y != view->rail_y);
    bool back = view->rail_pointed && in->x < view->rail_x;
    view->rail_pointed = true;
    view->rail_x = in->x;
    view->rail_y = in->y;
    if (at == RAIL_UNSET || at >= providers.len)
        return;
    size_t active_idx = 0;
    selected_provider(&active_idx);
    if (at != active_idx) {
        if (!moved || rail_heading_right(view, in, back, active_idx))
            return;
        select_provider_index((int)at, false);
    }
    view->rail_from = at;
    view->rail_from_x = in->x;
    view->rail_from_y = in->y;
}

static bool rail_input(atom_widget *w, const struct atom_canvas_input *in,
    void *data)
{
    struct panel_view *view = data;
    if (!view || view != open_panel)
        return false;
    switch (in->type) {
    case ATOM_CANVAS_MOTION:
    case ATOM_CANVAS_LEAVE: {
        size_t at = in->type == ATOM_CANVAS_MOTION ? rail_hit(w, in) : RAIL_UNSET;
        rail_point(view, in, at);
        if (at != view->rail_hover) {
            view->rail_hover = at;
            atom_canvas_cursor_set(w, at == RAIL_UNSET ?
                ATOM_CANVAS_CURSOR_DEFAULT : ATOM_CANVAS_CURSOR_POINTER);
            atom_canvas_redraw(w);
        }
        return true;
    }
    case ATOM_CANVAS_PRESS:
        view->rail_pressed = in->button == ATOM_POINTER_LEFT ? w : NULL;
        view->rail_pressed_at = rail_hit(w, in);
        return true;
    case ATOM_CANVAS_RELEASE: {
        size_t at = rail_hit(w, in);
        bool click = view->rail_pressed == w && at == view->rail_pressed_at &&
            at != RAIL_UNSET && in->inside;
        view->rail_pressed = NULL;
        if (!click)
            return true;
        view->rail_focused = true;
        view->rail_from = at;
        view->rail_from_x = in->x;
        view->rail_from_y = in->y;
        atom_focus(w);
        select_provider_index((int)at, false);
        atom_canvas_redraw(w);
        return true;
    }
    case ATOM_CANVAS_KEY:
        if (!(view->rail_focused || atom_focused(w)) || in->mods != 0)
            return false;
        if (in->key == ATOM_KEY_UP) {
            size_t idx = 0;
            selected_provider(&idx);
            select_provider_index((int)idx - 1, true);
            return true;
        }
        if (in->key == ATOM_KEY_DOWN) {
            agents_next();
            return true;
        }
        return false;
    default:
        return false;
    }
}

static void sync_rail(struct panel_view *view)
{
    if (!view || !view->rail_slot)
        return;
    if (!providers.len) {
        view->rail_rows_count = 0;
        view->rail_hover = RAIL_UNSET;
        view->rail_from = RAIL_UNSET;
        view->rail_pointed = false;
        view->rail_pressed = NULL;
        atom_visible_set(view->rail_slot, false);
        return;
    }
    atom_visible_set(view->rail_slot, true);
    if (view->rail && view->rail_rows_count != providers.len) {
        view->rail_rows_count = providers.len;
        if (view->rail_hover >= providers.len)
            view->rail_hover = RAIL_UNSET;
        if (view->rail_from >= providers.len)
            view->rail_from = RAIL_UNSET;
        atom_min_size(view->rail, RAIL_WIDTH,
            (int)providers.len * RAIL_ROW_H + RAIL_KEY_H);
    }
    if (view->rail)
        atom_canvas_redraw(view->rail);
}

static void sync_refresh_button(struct panel_view *view)
{
    if (!view || !view->refresh_btn)
        return;
    const bool busy = update_job != NULL;
    atom_button_text_set(view->refresh_btn, busy ? "Refreshing\xe2\x80\xa6" : "Refresh");
    atom_disabled_set(view->refresh_btn, busy);
    atom_tooltip_set(view->refresh_btn,
        busy ? "Refreshing agent usage and limits\xe2\x80\xa6"
             : "Refresh agent usage and limits (r)");
}

static void refresh_clicked(atom_widget *button, void *unused)
{
    (void)button;
    (void)unused;
    agents_refresh();
}

static void key_prev(atom_widget *w, void *unused)
{
    (void)w;
    (void)unused;
    size_t idx = 0;
    selected_provider(&idx);
    select_provider_index((int)idx - 1, true);
}

static void key_next(atom_widget *w, void *unused)
{
    (void)w;
    (void)unused;
    agents_next();
}

static void key_refresh(atom_widget *w, void *unused)
{
    (void)w;
    (void)unused;
    agents_refresh();
}

static void key_toggle_focus(atom_widget *w, void *data)
{
    (void)w;
    if (!open_panel)
        return;
    bool back = data != NULL;
    atom_widget *order[3];
    size_t n = 0;
    if (providers.len && open_panel->rail)
        order[n++] = open_panel->rail;
    if (open_panel->details_scroller)
        order[n++] = open_panel->details_scroller;
    if (open_panel->close_btn)
        order[n++] = open_panel->close_btn;
    if (n == 0)
        return;
    size_t cur = n;
    for (size_t i = 0; i < n; i++) {
        if (atom_focused(order[i])) {
            cur = i;
            break;
        }
    }
    if (cur == n)
        cur = (open_panel->rail_focused && providers.len) ? 0 : (n > 1 ? 1 : 0);
    size_t next = back ? (cur + n - 1) % n : (cur + 1) % n;
    atom_widget *target = order[next];
    open_panel->rail_focused = (target == open_panel->rail);
    atom_focus(target);
    if (open_panel->rail)
        atom_canvas_redraw(open_panel->rail);
}

static char *hero_meta(const struct provider *p)
{
    if (*p->usage_status)
        return strdup(p->usage_status);
    if (!*p->tier_label)
        return strdup("Subscription");
    char *s = strdup(p->tier_label);
    if (s)
        s[0] = (char)toupper((unsigned char)s[0]);
    return s;
}

static void populate_provider_details(atom_widget *col, const struct provider *p,
    int64_t current_ms, atom_widget **refresh_out)
{
    /* Compact sub-header: tier/status + refresh action */
    atom_widget *header = atom_box_add(col, ATOM_HORIZONTAL);
    atom_box_padding_set(header, 0);
    atom_box_spacing_set(header, 6);
    OWNED char *meta = hero_meta(p);
    atom_widget *sub = atom_label_add(header, meta);
    atom_expand(sub, 1, 0);
    atom_align(sub, ATOM_FILL, ATOM_CENTER);
    atom_style(sub, *p->usage_status ? "danger" : "muted");
    atom_widget *refresh_btn = applet_button(header, "Refresh", refresh_clicked, NULL);
    if (refresh_btn)
        atom_tooltip_set(refresh_btn, "Refresh agent usage and limits (r)");
    if (refresh_out)
        *refresh_out = refresh_btn;

    /* Auth / status notice */
    if (*p->usage_status && *p->auth_help) {
        atom_widget *card = atom_box_add(col, ATOM_VERTICAL);
        atom_style(card, "card");
        atom_box_padding_set(card, 8);
        atom_widget *help = atom_label_add(card, p->auth_help);
        atom_style(help, "small");
        atom_label_wrap_set(help, true);
    }

    /* Balance section */
    if (p->balance.present) {
        atom_separator_add(col);
        atom_widget *hdr = atom_label_add(col, "BALANCE");
        atom_style(hdr, "heading");
        atom_widget *row = atom_box_add(col, ATOM_HORIZONTAL);
        atom_box_padding_set(row, 0);
        atom_widget *lbl = atom_label_add(row, "Prepaid credits");
        atom_expand(lbl, 1, 0);
        OWNED char *rem = format_money(p->balance.remaining, p->balance.currency);
        atom_widget *val = atom_label_add(row, rem);
        bool bal_alarm = provider_balance_alarming(p);
        if (bal_alarm)
            atom_style(val, "danger");
        if (p->balance.funded > 0.0) {
            meter_add(col, p->balance.remaining / p->balance.funded, bal_alarm, true, 6);
            OWNED char *spent = format_money(p->balance.spent, p->balance.currency);
            OWNED char *funded = format_money(p->balance.funded, p->balance.currency);
            OWNED char *detail = format("%s spent of %s funded%s",
                spent, funded, p->balance.estimated ? " \xc2\xb7 estimated" : "");
            atom_widget *det = atom_label_add(col, detail);
            atom_style(det, "muted");
        }
    }

    /* Limits section */
    if (p->limits.len) {
        atom_separator_add(col);
        atom_widget *hdr = atom_label_add(col, "LIMITS");
        atom_style(hdr, "heading");
        if (p->limits_stale) {
            OWNED char *known = format_timestamp(p->limits_updated_at);
            OWNED char *stale = *known ?
                format("Last known %s", known) : strdup("Last known");
            atom_widget *sl = atom_label_add(col, stale);
            atom_style(sl, "muted");
        }
        for (size_t i = 0; i < p->limits.len; i++) {
            const struct limit_window *w = TAM_VEC_GET(&p->limits, struct limit_window, i);
            bool alarm = w->percent >= 0.9;
            atom_widget *row = atom_box_add(col, ATOM_HORIZONTAL);
            atom_box_padding_set(row, 0);
            atom_widget *lbl = atom_label_add(row, w->title);
            atom_expand(lbl, 1, 0);
            OWNED char *pct = format("%d%%", (int)llround(w->percent * 100.0));
            atom_widget *val = atom_label_add(row, pct);
            atom_style(val, alarm ? "danger" : "small");
            meter_add(col, w->percent, alarm, true, 6);
            OWNED char *rst = reset_line(w->reset_at, w->reset_ms, current_ms);
            if (*rst) {
                atom_widget *rl = atom_label_add(col, rst);
                atom_style(rl, "muted");
            }
        }
    }

    /* Usage by day */
    if (p->recent_days.len) {
        atom_separator_add(col);
        atom_widget *hdr = atom_label_add(col,
            p->tokens_available ? "TOKENS BY DAY" : "PROMPTS BY DAY");
        atom_style(hdr, "heading");
        int64_t peak = 1;
        for (size_t i = 0; i < p->recent_days.len; i++) {
            const struct day_row *d = TAM_VEC_GET(&p->recent_days, struct day_row, i);
            if (d->count > peak)
                peak = d->count;
        }
        OWNED char *today = date_text(current_ms);
        for (size_t i = 0; i < p->recent_days.len; i++) {
            const struct day_row *d = TAM_VEC_GET(&p->recent_days, struct day_row, i);
            bool is_today = !strcmp(d->date, today);
            char dlabel[24];
            OWNED char *tip = NULL;
            day_label_and_tooltip(p, d, is_today, dlabel, sizeof(dlabel), &tip);
            atom_widget *row = atom_box_add(col, ATOM_HORIZONTAL);
            atom_box_padding_set(row, 0);
            atom_box_spacing_set(row, 8);
            atom_widget *dl = atom_label_add(row, dlabel);
            atom_min_size(dl, 48, 0);
            atom_style(dl, is_today ? "small" : "muted");
            atom_widget *bar = meter_add(row, (double)d->count / (double)peak,
                false, is_today, 6);
            OWNED char *val_str = p->tokens_available ?
                format_token_count(d->count) :
                format("%lld", (long long)d->count);
            atom_widget *vl = atom_label_add(row, val_str);
            atom_min_size(vl, 48, 0);
            atom_style(vl, is_today ? "small" : "muted");
            if (tip) {
                atom_tooltip_set(dl, tip);
                if (bar)
                    atom_tooltip_set(bar, tip);
                atom_tooltip_set(vl, tip);
            }
        }
    }

    /* Tokens by model */
    if (p->tokens_available && p->models.len) {
        atom_separator_add(col);
        atom_widget *hdr = atom_label_add(col, "TOKENS BY MODEL");
        atom_style(hdr, "heading");
        int64_t top = MAX(1, TAM_VEC_GET(&p->models, struct model_row, 0)->total);
        for (size_t i = 0; i < p->models.len; i++) {
            const struct model_row *m = TAM_VEC_GET(&p->models, struct model_row, i);
            OWNED char *in_s = format_token_count(m->input);
            OWNED char *out_s = format_token_count(m->output);
            OWNED char *cr_s = format_token_count(m->cache_read);
            OWNED char *cw_s = format_token_count(m->cache_write);
            OWNED char *tip = format("In %s \xc2\xb7 out %s \xc2\xb7 cache read %s \xc2\xb7 cache write %s",
                in_s, out_s, cr_s, cw_s);
            atom_widget *row = atom_box_add(col, ATOM_HORIZONTAL);
            atom_box_padding_set(row, 0);
            atom_box_spacing_set(row, 8);
            atom_widget *ml = atom_label_add(row, m->name);
            atom_expand(ml, 1, 0);
            OWNED char *tot = format_token_count(m->total);
            atom_widget *mv = atom_label_add(row, tot);
            atom_style(mv, "muted");
            atom_widget *bar = meter_add(col, (double)m->total / (double)top, false, false, 4);
            atom_tooltip_set(ml, tip);
            atom_tooltip_set(mv, tip);
            if (bar)
                atom_tooltip_set(bar, tip);
        }
    }
}

static void sync_footer(struct panel_view *view, const struct provider *p)
{
    if (!view || !view->footer_slot)
        return;
    if (view->footer) {
        atom_del(view->footer);
        view->footer = NULL;
        view->footer_version = NULL;
    }
    view->footer = atom_box_add(view->footer_slot, ATOM_VERTICAL);
    if (!view->footer)
        return;
    atom_expand(view->footer, 1, 0);
    atom_box_padding_set(view->footer, 0);
    atom_box_spacing_set(view->footer, 4);
    atom_separator_add(view->footer);

    atom_widget *row = atom_box_add(view->footer, ATOM_HORIZONTAL);
    if (!row)
        return;
    atom_expand(row, 1, 0);
    atom_box_padding_set(row, 2);
    atom_box_spacing_set(row, 8);

    if (sync_status && *sync_status) {
        atom_widget *sf = atom_label_add(row, sync_status);
        atom_style(sf, "small");
        atom_expand(sf, 1, 0);
        atom_align(sf, ATOM_START, ATOM_CENTER);
    } else if (p && p->sync_enabled && p->sync_device_count > 0) {
        OWNED char *merged = format("Merged from %d device%s",
            p->sync_device_count, p->sync_device_count == 1 ? "" : "s");
        atom_widget *sf = atom_label_add(row, merged);
        atom_style(sf, "small");
        atom_expand(sf, 1, 0);
        atom_align(sf, ATOM_START, ATOM_CENTER);
    } else {
        atom_widget *spacer = atom_box_add(row, ATOM_HORIZONTAL);
        if (spacer) {
            atom_box_padding_set(spacer, 0);
            atom_expand(spacer, 1, 0);
        }
    }

    view->footer_version = atom_label_add(row, "fred.agents v" AGENTS_VERSION);
    if (view->footer_version) {
        atom_style(view->footer_version, "small");
        atom_align(view->footer_version, ATOM_END, ATOM_CENTER);
    }
}

static void update_anticipated_size(struct panel_view *view, int64_t current_ms)
{
    if (!view || !view->details_host || !providers.len) {
        if (view)
            view->anticipated_h = 0;
        return;
    }
    int scale120 = 120;
    atom_widget *cal = atom_box_add(view->details_host, ATOM_VERTICAL);
    if (cal) {
        atom_min_size(cal, 0, 120);
        int measured = atom_widget_content_height(cal, 120);
        if (measured > 0)
            scale120 = measured;
        atom_del(cal);
    }
    int probe_w = atom_geometry(view->details_host).w;
    if (probe_w <= 0)
        probe_w = (DETAILS_FALLBACK_WIDTH * scale120 + 60) / 120;

    int max_dev_h = 0;
    for (size_t i = 0; i < providers.len; i++) {
        const struct provider *cand = provider_at(i);
        atom_widget *probe = atom_box_add(view->details_host, ATOM_VERTICAL);
        if (!probe)
            continue;
        atom_box_padding_set(probe, 4);
        atom_box_spacing_set(probe, 8);
        populate_provider_details(probe, cand, current_ms, NULL);
        int h = atom_widget_content_height(probe, probe_w);
        if (h > max_dev_h)
            max_dev_h = h;
        atom_del(probe);
    }
    view->anticipated_h = max_dev_h > 0 ?
        (max_dev_h * 120 + scale120 - 1) / scale120 : 0;
}

static void render_panel(void)
{
    if (!open_panel)
        return;
    const struct provider *p = selected_provider(NULL);
    int64_t current_ms = wall_ms();
    sync_rail(open_panel);
    sync_footer(open_panel, p);

    if (open_panel->details) {
        atom_del(open_panel->details);
        open_panel->details = NULL;
        open_panel->details_scroller = NULL;
        open_panel->refresh_btn = NULL;
    }
    if (p && open_panel->anticipated_h <= 0)
        update_anticipated_size(open_panel, current_ms);

    open_panel->details = atom_box_add(open_panel->details_host, ATOM_VERTICAL);
    if (!open_panel->details)
        return;
    atom_expand(open_panel->details, 1, 1);
    atom_box_padding_set(open_panel->details, 0);
    atom_box_spacing_set(open_panel->details, 8);

    atom_widget *scroller = atom_scroller_add(open_panel->details);
    if (!scroller)
        return;
    open_panel->details_scroller = scroller;
    atom_expand(scroller, 1, 1);
    atom_scroller_keyboard_set(scroller, true);
    atom_widget *col = atom_box_add(scroller, ATOM_VERTICAL);
    if (!col)
        return;
    atom_box_padding_set(col, 4);
    atom_box_spacing_set(col, 8);

    if (!p) {
        atom_widget *empty = atom_label_add(col,
            "No AI coding subscriptions found.\nAgents show up here once you've used them.");
        atom_style(empty, "muted");
        atom_label_wrap_set(empty, true);
        return;
    }

    populate_provider_details(col, p, current_ms, &open_panel->refresh_btn);
    sync_refresh_button(open_panel);
    if (open_panel->anticipated_h > 0)
        atom_min_size(col, 0, open_panel->anticipated_h);
}

static bool panel_tick(void *unused)
{
    (void)unused;
    if (!open_panel)
        return false;
    rebuild_providers();
    return true;
}

static void panel_destroyed(atom_widget *widget, void *data)
{
    (void)widget;
    struct panel_view *view = data;
    applet_timer_stop(&view->tick_timer);
    view->win = NULL;
    if (open_panel == view)
        open_panel = NULL;
    free(view);
}

static bool build(atom_widget *parent)
{
    atom_widget *root = atom_box_add(parent, ATOM_VERTICAL);
    if (!root)
        return false;
    atom_expand(root, 1, 1);
    atom_box_padding_set(root, 0);
    atom_box_spacing_set(root, 4);
    struct panel_view *view = calloc(1, sizeof *view);
    if (!view) {
        atom_del(root);
        return false;
    }
    view->root = root;
    view->win = atom_window(root);
    view->rail_hover = RAIL_UNSET;
    view->rail_from = RAIL_UNSET;
    view->rail_pressed_at = RAIL_UNSET;
    atom_widget *hdr = applet_panel_header(root);
    if (hdr) {
        atom_widget *title = atom_label_add(hdr, "AI Agents");
        atom_style(title, "title");
        atom_expand(title, 1, 0);
        view->close_btn = atom_panel_header_close_get(hdr);
    }
    view->main_row = atom_box_add(root, ATOM_HORIZONTAL);
    view->footer_slot = atom_box_add(root, ATOM_VERTICAL);
    if (!view->main_row || !view->footer_slot ||
        atom_on(root, ATOM_DESTROY, panel_destroyed, view) != 0) {
        atom_del(root);
        free(view);
        return false;
    }
    atom_expand(view->main_row, 1, 1);
    atom_box_padding_set(view->main_row, 0);
    atom_box_spacing_set(view->main_row, 8);

    view->rail_slot = atom_box_add(view->main_row, ATOM_HORIZONTAL);
    view->details_host = atom_box_add(view->main_row, ATOM_VERTICAL);
    if (!view->rail_slot || !view->details_host) {
        atom_del(root);
        free(view);
        return false;
    }
    atom_expand(view->rail_slot, 0, 1);
    atom_box_padding_set(view->rail_slot, 0);
    atom_box_spacing_set(view->rail_slot, 8);

    view->rail_scroller = atom_scroller_add(view->rail_slot);
    view->rail_sep = atom_separator_add(view->rail_slot);
    if (!view->rail_scroller || !view->rail_sep) {
        atom_del(root);
        free(view);
        return false;
    }
    atom_expand(view->rail_scroller, 0, 1);
    atom_min_size(view->rail_scroller, RAIL_WIDTH, 0);
    view->rail = atom_canvas_add(view->rail_scroller, draw_rail, view);
    if (!view->rail) {
        atom_del(root);
        free(view);
        return false;
    }
    atom_canvas_input_set(view->rail, rail_input, view);
    atom_canvas_cursor_set(view->rail, ATOM_CANVAS_CURSOR_DEFAULT);
    atom_expand(view->rail, 1, 0);
    atom_align(view->rail, ATOM_FILL, ATOM_START);

    atom_expand(view->details_host, 1, 1);
    atom_box_padding_set(view->details_host, 0);
    atom_box_spacing_set(view->details_host, 0);
    atom_expand(view->footer_slot, 1, 0);
    atom_box_padding_set(view->footer_slot, 0);
    atom_box_spacing_set(view->footer_slot, 0);

    atom_scope_key(root, 0, ATOM_KEY_H, key_prev, NULL);
    atom_scope_key(root, 0, ATOM_KEY_LEFT, key_prev, NULL);
    atom_scope_key(root, 0, ATOM_KEY_K, key_prev, NULL);
    atom_scope_key(root, 0, ATOM_KEY_L, key_next, NULL);
    atom_scope_key(root, 0, ATOM_KEY_RIGHT, key_next, NULL);
    atom_scope_key(root, 0, ATOM_KEY_J, key_next, NULL);
    atom_scope_key(root, 0, ATOM_KEY_R, key_refresh, NULL);
    atom_scope_key(root, 0, ATOM_KEY_TAB, key_toggle_focus, NULL);
    atom_scope_key(root, ATOM_MOD_SHIFT, ATOM_KEY_TAB, key_toggle_focus, (void *)1);
    open_panel = view;
    applet_timer_set(&view->tick_timer, PANEL_TICK_MS, panel_tick);
    rescan_usage_dir();
    if (sync_configured())
        sync_dirty = true;
    rebuild_providers();
    run_update(UPDATE_LIMITS, NULL);
    return true;
}

/* ---------------- Settings, calls and the connection to the dock ---------------- */

static bool differs(char **kept, const char *next)
{
    if (same_text(*kept, next))
        return false;
    free(*kept);
    *kept = strdup(next);
    return true;
}

/* refreshIntervalSec, providers.NAME.enabled and the four sync settings. */
static bool apply_settings(tam_jtree *entry)
{
    bool changed = false;
    const double wanted = tam_jtree_num(entry, "refreshIntervalSec", DEFAULT_REFRESH_SEC);
    const int interval = !isfinite(wanted) ? DEFAULT_REFRESH_SEC :
        (int)CLAMP(wanted, MIN_REFRESH_SEC, MAX_REFRESH_SEC);
    if (interval != refresh_interval_sec) {
        refresh_interval_sec = interval;
        changed = true;
    }

    tam_jtree *off = tam_jtree_new_object();
    tam_jtree *configs = tam_jtree_object_get(entry, "providers");
    if (tam_jtree_is_type(configs, TAM_JTREE_OBJECT)) {
        tam_jtree_object_foreach(configs, id, config) {
            if (tam_jtree_is_type(config, TAM_JTREE_OBJECT) &&
                !json_flag(config, "enabled", true))
                tam_jtree_object_add(off, id, tam_jtree_new_boolean(true));
        }
    }
    const bool same = disabled ? tam_jtree_equal(off, disabled) :
        tam_jtree_object_length(off) == 0;
    tam_jtree_put(disabled);
    disabled = off;
    if (!same) {
        changed = true;
        sync_dirty = true;
    }

    tam_jtree *mode = tam_jtree_object_get(entry, "syncMode");
    if (!mode)
        mode = tam_jtree_object_get(entry, "syncEnabled");
    const bool enabled = parse_sync_enabled(mode);
    bool moved = enabled != sync_config.enabled;
    sync_config.enabled = enabled;
    moved |= differs(&sync_config.dir, tam_jtree_str(entry, "syncDir", ""));
    moved |= differs(&sync_config.file, tam_jtree_str(entry, "syncFileName", ""));
    moved |= differs(&sync_config.device, tam_jtree_str(entry, "syncDeviceId", ""));
    if (moved) {
        sync_dirty = true;
        changed = true;
    }
    return changed;
}

static void read_settings(tam_jtree *entry)
{
    const int interval = refresh_interval_sec;
    const bool changed = apply_settings(entry);
    if (!started || !changed)
        return;
    rebuild_providers();
    if (interval != refresh_interval_sec)
        schedule_update();
}

static void agents_refresh(void)
{
    if (sync_configured())
        sync_dirty = true;
    if (offline) {
        if (rescan_usage_dir() || sync_dirty)
            rebuild_providers();
        return;
    }
    run_update(UPDATE_FORCE, NULL);
}

static void agents_next(void)
{
    size_t index = 0;
    selected_provider(&index);
    select_provider_index((int)index + 1, true);
}

static void agents_launch(void)
{
    OWNED char *helper = forecast_helper("tam-agent");
    const char *argv[] = { helper ? helper : "tam-agent", "--pick", NULL };
    if (tam_spawn_detached(argv) != 0)
        fprintf(stderr, "tam-agents: cannot launch tam-agent: %s\n", strerror(errno));
}

static void start_agents(void)
{
    const char *setting = getenv("TAMLINUX_AGENTS_OFFLINE");
    offline = setting && strcmp(setting, "1") == 0;
    started = true;
    records = TAM_VEC_INIT(struct local_record *);
    providers = TAM_VEC_INIT(struct provider *);
    usage_dir = tam_xdg_path(TAM_XDG_STATE, "agents", "usage", false);
    /* The folder has to exist to be watched. */
    watcher = tam_watch_new(atom_main_loop(), 0);
    if (!usage_dir || !tam_fs_mkdir_p(usage_dir, 0700) ||
        tam_watch_add_dir(watcher, usage_dir, usage_changed, NULL) < 0)
        fprintf(stderr, "tam-agents: cannot watch the usage folder: %s\n",
            strerror(errno));
    sync_dirty = true;
    rescan_usage_dir();
    rebuild_providers(); /* sends the first item */
    run_update(UPDATE_NORMAL, NULL);
    schedule_update();
}

static void stop_agents(void)
{
    started = false;
    CLEAR(&update_job, tam_exec_finish);
    pending_update = UPDATE_NONE;
    applet_timer_stop(&due_timer);
    applet_timer_stop(&retry_timer);
    if (open_panel)
        applet_timer_stop(&open_panel->tick_timer);
    CLEAR(&watcher, tam_watch_free);
    clear_providers();
    tam_vec_free(&providers);
    records_free(&records);
    CLEAR(&aggregate_data, tam_jtree_put);
    CLEAR(&disabled, tam_jtree_put);
    CLEAR(&usage_dir, free);
    CLEAR(&selected_id, free);
    CLEAR(&sync_config.dir, free);
    CLEAR(&sync_config.file, free);
    CLEAR(&sync_config.device, free);
    sync_config.enabled = false;
    sync_status = NULL;
}

/* The middle button shows the next agent, the right one starts it. */
static void click(bool middle)
{
    if (middle)
        agents_next();
    else
        agents_launch();
}

static void action(const char *name)
{
    if (strcmp(name, "refresh") == 0)
        agents_refresh();
    else
        agents_next();
}

const struct applet agents_applet = {
    .name = "agents",
    .process = "tam-agents",
    .id = AGENTS_ID,
    .actions = "refresh,next",
    .width = PANEL_WIDTH,
    .settings = read_settings,
    .start = start_agents,
    .stop = stop_agents,
    .panel = build,
    .click = click,
    .action = action,
};
