/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The records, the merge, the settings and the panel, without a dock. */
#undef NDEBUG
#include <assert.h>

#include "count-timers.h"
#include "../src/agents.c"

#include <fcntl.h>
#include <unistd.h>

static void put_file(const char *path, const char *text)
{
    assert(tam_fs_write_atomic(path, text, strlen(text), 0, 0600) >= 0);
}

static char *temp_dir(void)
{
    char pattern[] = "/tmp/tam-lets-agents-XXXXXX";
    assert(mkdtemp(pattern));
    return strdup(pattern);
}

static void remove_tree(const char *path)
{
    const int tmp = open("/tmp", O_DIRECTORY | O_RDONLY);
    assert(tmp >= 0 && tam_fs_remove_tree(tmp, strrchr(path, '/') + 1) == 0);
    close(tmp);
}

/* What the dock's update did: notice new files, then draw. */
static void update(tam_jtree *entry)
{
    read_settings(entry);
    if (rescan_usage_dir() || sync_dirty)
        rebuild_providers();
}

static bool visible(void)
{
    return providers.len > 0;
}

static bool alarming(void)
{
    return provider_alarming(selected_provider(NULL));
}

static void test_formatting(void)
{
    OWNED char *t0 = format_token_count(42);
    OWNED char *t1 = format_token_count(1500);
    OWNED char *t2 = format_token_count(24500000);
    OWNED char *t3 = format_token_count(1200000000LL);
    assert(!strcmp(t0, "42"));
    assert(!strcmp(t1, "1.5K"));
    assert(!strcmp(t2, "24.5M"));
    assert(!strcmp(t3, "1.2B"));

    OWNED char *m1 = friendly_model_name("claude-opus-4-8-20261101");
    OWNED char *m2 = friendly_model_name("gpt-5.6-sol");
    OWNED char *m3 = friendly_model_name("deepseek-r1");
    OWNED char *m4 = friendly_model_name("");
    assert(!strcmp(m1, "Opus 4.8"));
    assert(!strcmp(m2, "GPT 5.6 Sol"));
    assert(!strcmp(m3, "DeepSeek R1"));
    assert(!strcmp(m4, "Unknown"));

    OWNED char *w1 = window_title("Session (5-hour)", "");
    OWNED char *w2 = window_title("7-day weekly", "");
    OWNED char *w3 = window_title("Monthly (billing cycle)", "");
    OWNED char *w4 = window_title("Opus 5 (1M context)", "Opus 5");
    assert(!strcmp(w1, "Session"));
    assert(!strcmp(w2, "Weekly"));
    assert(!strcmp(w3, "Monthly"));
    assert(!strcmp(w4, "Opus 5"));

    OWNED char *c1 = format_money(12.5, "USD");
    OWNED char *c2 = format_money(7.0, "eur");
    OWNED char *c3 = format_money(3.25, "CAD");
    assert(!strcmp(c1, "$12.50"));
    assert(!strcmp(c2, "\xe2\x82\xac" "7.00"));
    assert(!strcmp(c3, "CAD 3.25"));

    int64_t future = parse_iso_ms("2030-01-05T12:30:00Z");
    int64_t base = parse_iso_ms("2030-01-03T10:15:00Z");
    OWNED char *rl = reset_line("2030-01-05T12:30:00Z", future, base);
    assert(strncmp(rl, "Resets in 2d 2h 15m at ", 23) == 0);
    OWNED char *expired = reset_line("2030-01-05T12:30:00Z", base, future);
    assert(!*expired);
}

static void test_sync_aggregation(void)
{
    int64_t now = parse_iso_ms("2026-11-30T15:00:00Z");
    const char *s1 =
        "{\"deviceId\":\"desktop\",\"providers\":{"
        "\"claude\":{\"providerName\":\"Claude\",\"scope\":\"device\","
        "\"todayPrompts\":10,\"todaySessions\":2,\"todayTotalTokens\":1000,"
        "\"totalPrompts\":100,\"totalSessions\":20,\"activeDays\":5,"
        "\"activeDates\":[\"2026-11-29\",\"2026-11-30\"],"
        "\"recentDays\":[{\"date\":\"2026-11-30\",\"messageCount\":1000}],"
        "\"modelUsage\":{\"claude-opus-4-8\":{\"inputTokens\":400,\"outputTokens\":600}}},"
        "\"acct\":{\"providerName\":\"Acct\",\"scope\":\"account\","
        "\"todayPrompts\":5,\"totalPrompts\":50,\"activeDays\":3}}}";
    const char *s2 =
        "{\"deviceId\":\"laptop\",\"providers\":{"
        "\"claude\":{\"providerName\":\"Claude\",\"scope\":\"device\","
        "\"todayPrompts\":7,\"todaySessions\":1,\"todayTotalTokens\":500,"
        "\"totalPrompts\":40,\"totalSessions\":8,\"activeDays\":2,"
        "\"activeDates\":[\"2026-11-30\",\"2026-11-28\"],"
        "\"recentDays\":[{\"date\":\"2026-11-30\",\"messageCount\":500}],"
        "\"modelUsage\":{\"claude-opus-4-8\":{\"inputTokens\":100,\"outputTokens\":200}}},"
        "\"acct\":{\"providerName\":\"Acct\",\"scope\":\"account\","
        "\"todayPrompts\":8,\"totalPrompts\":60,\"activeDays\":4}}}";
    tam_jtree *docs[] = {
        tam_jtree_parse_strict(s1, strlen(s1), TAM_JTREE_OBJECT),
        tam_jtree_parse_strict(s2, strlen(s2), TAM_JTREE_OBJECT),
    };
    const tam_vec_t snaps = {.data = docs, .len = 2, .cap = 2, .elem_size = sizeof *docs};
    tam_jtree *agg = aggregate_snapshots(&snaps, now);
    assert(agg != NULL);
    assert(json_i64(agg, "deviceCount") == 2);
    tam_jtree *provs = tam_jtree_object_get(agg, "providers");
    tam_jtree *claude = tam_jtree_object_get(provs, "claude");
    assert(json_i64(claude, "todayPrompts") == 17);
    assert(json_i64(claude, "todayTotalTokens") == 1500);
    assert(json_i64(claude, "activeDays") == 5);
    tam_jtree *acct = tam_jtree_object_get(provs, "acct");
    assert(json_i64(acct, "todayPrompts") == 8);
    assert(json_i64(acct, "totalPrompts") == 60);
    tam_jtree_put(agg);
    tam_jtree_put(docs[0]);
    tam_jtree_put(docs[1]);
}

static void test_lifecycle_and_panel(void)
{
    OWNED char *tmp = temp_dir();
    assert(tmp != NULL);
    OWNED char *dir = format("%s/tamlinux/agents/usage", tmp);
    assert(tam_fs_mkdir_p(dir, 0700));
    setenv("XDG_STATE_HOME", tmp, 1);
    setenv("TAMLINUX_AGENTS_OFFLINE", "1", 1);

    assert(atom_init() == 0);
    start_agents();
    update(NULL);
    assert(!visible());

    const char *claude_json =
        "{\"id\":\"claude\",\"name\":\"Claude\",\"ready\":true,\"tierLabel\":\"max\","
        "\"todayPrompts\":12,\"todaySessions\":3,\"todayTotalTokens\":500000,"
        "\"totalPrompts\":90,\"totalSessions\":15,\"activeDays\":10,"
        "\"limits\":[{\"label\":\"Session (5-hour)\",\"percent\":0.92,\"resetsAt\":\"2099-01-01T12:00:00Z\"}],"
        "\"recentDays\":[{\"date\":\"2026-11-30\",\"messageCount\":500000}],"
        "\"modelUsage\":{\"claude-opus-4-8\":{\"inputTokens\":1000,\"outputTokens\":2000,\"cacheReadInputTokens\":497000}}}";
    const char *cursor_json =
        "{\"id\":\"cursor\",\"name\":\"Cursor\",\"ready\":true,\"tierLabel\":\"pro\","
        "\"tokensAvailable\":false,\"todayPrompts\":5,\"todaySessions\":1,\"totalPrompts\":20,"
        "\"limits\":[{\"label\":\"Monthly\",\"percent\":0.40,\"resetsAt\":\"2099-01-10T00:00:00Z\"}],"
        "\"balance\":{\"remaining\":4.0,\"funded\":50.0,\"spent\":46.0,\"currency\":\"USD\",\"estimated\":true},"
        "\"recentDays\":[{\"date\":\"2026-11-30\",\"messageCount\":5}]}";
    OWNED char *p1 = format("%s/claude.json", dir);
    OWNED char *p2 = format("%s/cursor.json", dir);
    put_file(p1, claude_json);
    put_file(p2, cursor_json);

    update(NULL);
    assert(visible());
    assert(alarming());
    assert(providers.len == 2);
    double rem_claude = 0.0, rem_cursor = 0.0, avg = 0.0;
    size_t count = 0;
    assert(provider_remaining_pct(provider_at(0), &rem_claude));
    assert(provider_remaining_pct(provider_at(1), &rem_cursor));
    assert(fabs(rem_claude - 8.0) < 1e-6);
    assert(fabs(rem_cursor - 60.0) < 1e-6);
    assert(aggregate_remaining_pct(&providers, &avg, &count));
    assert(count == 2 && fabs(avg - 34.0) < 1e-6);

    /* Disabling claude hides it and switches active provider to cursor. */
    const char *cfg_str = "{\"providers\":{\"claude\":{\"enabled\":false}}}";
    tam_jtree *cfg = tam_jtree_parse_strict(cfg_str, strlen(cfg_str), TAM_JTREE_OBJECT);
    update(cfg);
    assert(visible());
    assert(alarming()); /* cursor balance 4/50 <= 10% */
    assert(providers.len == 1 && !strcmp(provider_at(0)->id, "cursor"));
    tam_jtree_put(cfg);

    /* Re-enable both and verify offscreen panel rendering, left rail, and hover switching. */
    update(NULL);
    atom_widget *win = atom_win_offscreen(PANEL_WIDTH, 500, 120);
    assert(win != NULL);
    assert(build(win));
    assert(open_panel != NULL);
    assert(open_panel->rail_slot != NULL);
    assert(open_panel->rail_scroller != NULL);
    assert(open_panel->rail != NULL);
    assert(open_panel->rail_rows_count == 2);
    assert(atom_win_render(win) != NULL);

    /* Left rail sits to the left of the details pane, and footer below both. */
    struct atom_rect rail_geom = atom_geometry(open_panel->rail_slot);
    struct atom_rect det_geom = atom_geometry(open_panel->details_host);
    struct atom_rect ftr_geom = atom_geometry(open_panel->footer_slot);
    assert(rail_geom.w > 0 && det_geom.x >= rail_geom.x + rail_geom.w);
    assert(ftr_geom.h > 0 && ftr_geom.y >= det_geom.y + det_geom.h);
    assert(ftr_geom.y >= rail_geom.y + rail_geom.h);

    /* Version message is right-aligned in the pinned footer. */
    assert(open_panel->footer_version != NULL);
    assert(!strcmp(atom_label_text_get(open_panel->footer_version),
        "fred.agents v" AGENTS_VERSION));
    struct atom_rect ver_geom = atom_geometry(open_panel->footer_version);
    assert(ver_geom.w > 0 && ver_geom.x > ftr_geom.x + ftr_geom.w / 2);

    /* Status dot colors & period columns: shortest time-out first, aligned in
     * col 0 (<1 day), col 1 (week), col 2 (month), with danger/muted fallback. */
    struct rail_dot dots[RAIL_MAX_DOTS];
    atom_color expected = 0;
    char hex[8];
    assert(rail_provider_dots(open_panel->rail, provider_at(0), dots, RAIL_MAX_DOTS) == 1);
    remaining_color_hex(8.0, hex);
    assert(atom_color_parse(hex, &expected) && dots[0].color == expected && dots[0].col == 0);
    assert(rail_provider_dots(open_panel->rail, provider_at(1), dots, RAIL_MAX_DOTS) == 1);
    remaining_color_hex(60.0, hex);
    assert(atom_color_parse(hex, &expected) && dots[0].color == expected && dots[0].col == 2);

    const char *grok_s =
        "{\"id\":\"grok\",\"name\":\"Grok Build\",\"limits\":["
        "{\"label\":\"Monthly (billing cycle)\",\"percent\":0.54,\"resetsAt\":\"2099-01-06T13:38:00Z\"},"
        "{\"label\":\"Auto usage (billing cycle)\",\"percent\":0.50,\"resetsAt\":\"2099-01-06T13:38:00Z\"},"
        "{\"label\":\"API usage (billing cycle)\",\"percent\":1.0,\"resetsAt\":\"2099-01-06T13:38:00Z\"}]}";
    const char *agy_s =
        "{\"id\":\"antigravity\",\"name\":\"Antigravity\",\"limits\":["
        "{\"label\":\"Gemini (Weekly)\",\"title\":\"Gemini Weekly\",\"percent\":0.71,\"resetsAt\":\"2099-01-01T00:00:00Z\"},"
        "{\"label\":\"Gemini (5-hour)\",\"title\":\"Gemini 5-hour\",\"percent\":0.01,\"resetsAt\":\"2099-01-01T00:00:00Z\"},"
        "{\"label\":\"Claude & GPT (Weekly)\",\"title\":\"Claude & GPT Weekly\",\"percent\":0.0,\"resetsAt\":\"\"},"
        "{\"label\":\"Claude & GPT (5-hour)\",\"title\":\"Claude & GPT 5-hour\",\"percent\":0.90,\"resetsAt\":\"2099-01-01T00:00:00Z\"}]}";
    const char *bal_only_s =
        "{\"id\":\"bal\",\"name\":\"Bal\",\"limits\":[],"
        "\"balance\":{\"remaining\":1.0,\"funded\":50.0,\"spent\":49.0,\"currency\":\"USD\"}}";
    const char *plain_s =
        "{\"id\":\"plain\",\"name\":\"Plain\",\"totalPrompts\":3,\"limits\":[]}";
    tam_jtree *grok_d = tam_jtree_parse_strict(grok_s, strlen(grok_s), TAM_JTREE_OBJECT);
    tam_jtree *agy_d = tam_jtree_parse_strict(agy_s, strlen(agy_s), TAM_JTREE_OBJECT);
    tam_jtree *bal_d = tam_jtree_parse_strict(bal_only_s, strlen(bal_only_s), TAM_JTREE_OBJECT);
    tam_jtree *plain_d = tam_jtree_parse_strict(plain_s, strlen(plain_s), TAM_JTREE_OBJECT);
    struct provider *p_grok = provider_build(grok_d, NULL, 0, wall_ms());
    struct provider *p_agy = provider_build(agy_d, NULL, 0, wall_ms());
    struct provider *p_bal = provider_build(bal_d, NULL, 0, wall_ms());
    struct provider *p_plain = provider_build(plain_d, NULL, 0, wall_ms());

    /* Antigravity limits are stably sorted shortest-first (5-hour before Weekly). */
    assert(p_agy->limits.len == 4);
    assert(!strcmp(TAM_VEC_GET(&p_agy->limits, struct limit_window, 0)->title, "Gemini 5-hour"));
    assert(!strcmp(TAM_VEC_GET(&p_agy->limits, struct limit_window, 1)->title, "Claude & GPT 5-hour"));
    assert(!strcmp(TAM_VEC_GET(&p_agy->limits, struct limit_window, 2)->title, "Gemini Weekly"));
    assert(!strcmp(TAM_VEC_GET(&p_agy->limits, struct limit_window, 3)->title, "Claude & GPT Weekly"));

    assert(rail_provider_dots(open_panel->rail, p_grok, dots, RAIL_MAX_DOTS) == 3);
    remaining_color_hex(46.0, hex);
    assert(atom_color_parse(hex, &expected) && dots[0].color == expected && dots[0].col == 2);
    remaining_color_hex(50.0, hex);
    assert(atom_color_parse(hex, &expected) && dots[1].color == expected && dots[1].col == 2);
    remaining_color_hex(0.0, hex);
    assert(atom_color_parse(hex, &expected) && dots[2].color == expected && dots[2].col == 2);

    assert(rail_provider_dots(open_panel->rail, p_agy, dots, RAIL_MAX_DOTS) == 4);
    remaining_color_hex(99.0, hex);
    assert(atom_color_parse(hex, &expected) && dots[0].color == expected && dots[0].col == 0);
    remaining_color_hex(10.0, hex);
    assert(atom_color_parse(hex, &expected) && dots[1].color == expected && dots[1].col == 0);
    remaining_color_hex(29.0, hex);
    assert(atom_color_parse(hex, &expected) && dots[2].color == expected && dots[2].col == 1);
    remaining_color_hex(100.0, hex);
    assert(atom_color_parse(hex, &expected) && dots[3].color == expected && dots[3].col == 1);

    /* Column slot sizing accommodates multiple dots per column (2 short, 2 weekly, 3 monthly). */
    struct provider *col_provs[] = { p_agy, p_grok };
    const tam_vec_t col_list = {
        .data = col_provs, .len = 2, .cap = 2, .elem_size = sizeof *col_provs
    };
    size_t slots[RAIL_DOT_COLS] = {0};
    rail_col_slots(&col_list, slots);
    assert(slots[0] == 2 && slots[1] == 2 && slots[2] == 3);

    assert(rail_provider_dots(open_panel->rail, p_bal, dots, RAIL_MAX_DOTS) == 1 &&
        dots[0].color == atom_widget_color(open_panel->rail, "danger") && dots[0].col == 0);
    assert(rail_provider_dots(open_panel->rail, p_plain, dots, RAIL_MAX_DOTS) == 1 &&
        dots[0].color == atom_widget_color(open_panel->rail, "muted") && dots[0].col == 0);
    provider_free(p_grok);
    provider_free(p_agy);
    provider_free(p_bal);
    provider_free(p_plain);
    tam_jtree_put(grok_d);
    tam_jtree_put(agy_d);
    tam_jtree_put(bal_d);
    tam_jtree_put(plain_d);

    /* Panel anticipates the tallest provider so switching agents does not grow height. */
    assert(open_panel->anticipated_h > 0);
    int height_claude = atom_widget_content_height(open_panel->root, PANEL_WIDTH);

    /* First motion over row 1 (resting pointer at open) must not switch away from claude. */
    atom_widget *rail_w = open_panel->rail;
    int row_h = atom_widget_px(rail_w, RAIL_ROW_H);
    assert(!strcmp(selected_provider(NULL)->id, "claude"));
    struct atom_canvas_input ev = {
        .type = ATOM_CANVAS_MOTION, .x = 20, .y = row_h + 10, .inside = true
    };
    assert(rail_input(rail_w, &ev, open_panel));
    assert(!strcmp(selected_provider(NULL)->id, "claude"));

    /* Moving on row 1 switches immediately without recreating the rail canvas. */
    ev.y = row_h + 14;
    assert(rail_input(rail_w, &ev, open_panel));
    assert(!strcmp(selected_provider(NULL)->id, "cursor"));
    assert(open_panel->rail == rail_w);
    assert(atom_win_render(win) != NULL);
    int height_cursor = atom_widget_content_height(open_panel->root, PANEL_WIDTH);
    assert(height_cursor == height_claude);

    /* Moving into the key region below the last row does not switch or hit an agent. */
    ev = (struct atom_canvas_input){
        .type = ATOM_CANVAS_MOTION, .x = 20, .y = 2 * row_h + 10, .inside = true
    };
    assert(rail_hit(rail_w, &ev) == RAIL_UNSET);
    assert(rail_input(rail_w, &ev, open_panel));
    assert(!strcmp(selected_provider(NULL)->id, "cursor"));

    /* Leaving the rail keeps the hovered provider active. */
    ev = (struct atom_canvas_input){ .type = ATOM_CANVAS_LEAVE, .inside = false };
    assert(rail_input(rail_w, &ev, open_panel));
    assert(!strcmp(selected_provider(NULL)->id, "cursor"));

    /* Clicking row 0 switches back to claude and focuses the rail. */
    ev = (struct atom_canvas_input){
        .type = ATOM_CANVAS_PRESS, .button = ATOM_POINTER_LEFT,
        .x = 20, .y = 10, .inside = true
    };
    assert(rail_input(rail_w, &ev, open_panel));
    ev.type = ATOM_CANVAS_RELEASE;
    assert(rail_input(rail_w, &ev, open_panel));
    assert(!strcmp(selected_provider(NULL)->id, "claude"));
    assert(open_panel->rail_focused);

    /* Moving diagonally rightward from active row 0 across row 1 does not switch. */
    ev = (struct atom_canvas_input){
        .type = ATOM_CANVAS_MOTION, .x = 20, .y = 10, .inside = true
    };
    assert(rail_input(rail_w, &ev, open_panel));
    ev = (struct atom_canvas_input){
        .type = ATOM_CANVAS_MOTION, .x = 60, .y = row_h + 8, .inside = true
    };
    assert(rail_input(rail_w, &ev, open_panel));
    assert(!strcmp(selected_provider(NULL)->id, "claude"));

    /* Vertical move onto row 1 switches to cursor. */
    ev = (struct atom_canvas_input){
        .type = ATOM_CANVAS_MOTION, .x = 50, .y = row_h + 12, .inside = true
    };
    assert(rail_input(rail_w, &ev, open_panel));
    assert(!strcmp(selected_provider(NULL)->id, "cursor"));

    /* Keyboard Up/Down steps agents when rail is focused, ignored when unfocused. */
    ev = (struct atom_canvas_input){ .type = ATOM_CANVAS_KEY, .key = ATOM_KEY_UP };
    assert(rail_input(rail_w, &ev, open_panel));
    assert(!strcmp(selected_provider(NULL)->id, "claude"));
    ev.key = ATOM_KEY_DOWN;
    assert(rail_input(rail_w, &ev, open_panel));
    assert(!strcmp(selected_provider(NULL)->id, "cursor"));
    key_toggle_focus(open_panel->root, NULL);
    assert(!open_panel->rail_focused);
    assert(!rail_input(rail_w, &ev, open_panel));
    assert(!strcmp(selected_provider(NULL)->id, "cursor"));
    key_toggle_focus(open_panel->root, NULL);
    assert(!open_panel->rail_focused);
    assert(open_panel->close_btn && atom_focused(open_panel->close_btn));
    key_toggle_focus(open_panel->root, NULL);
    assert(open_panel->rail_focused);
    key_toggle_focus(open_panel->root, (void *)1);
    assert(!open_panel->rail_focused);
    assert(open_panel->close_btn && atom_focused(open_panel->close_btn));
    key_toggle_focus(open_panel->root, NULL);
    assert(open_panel->rail_focused);

    /* Wheel scroll passes through unused to the rail scroller. */
    ev = (struct atom_canvas_input){
        .type = ATOM_CANVAS_SCROLL, .axis = ATOM_VERTICAL, .delta = 48.0
    };
    assert(!rail_input(rail_w, &ev, open_panel));

    /* Cycling with agents_next still switches cleanly. */
    agents_next();
    assert(!strcmp(selected_provider(NULL)->id, "claude"));
    agents_next();
    assert(!strcmp(selected_provider(NULL)->id, "cursor"));
    assert(atom_win_render(win) != NULL);

    /* Disabling a provider while open updates the rail to the remaining provider. */
    tam_jtree *cfg2 = tam_jtree_parse_strict(cfg_str, strlen(cfg_str), TAM_JTREE_OBJECT);
    update(cfg2);
    tam_jtree_put(cfg2);
    assert(open_panel->rail_rows_count == 1);
    assert(!strcmp(selected_provider(NULL)->id, "cursor"));
    assert(atom_win_render(win) != NULL);

    /* Many agents populate a scrollable rail and render cleanly. */
    for (int i = 0; i < 14; i++) {
        OWNED char *path = format("%s/agent-%02d.json", dir, i);
        OWNED char *body = format(
            "{\"id\":\"agent-%02d\",\"name\":\"Agent %02d\",\"ready\":true,"
            "\"totalPrompts\":%d,\"limits\":[{\"label\":\"5h window\",\"percent\":%.2f,"
            "\"resetsAt\":\"2099-01-01T00:00:00Z\"}]}",
            i, i, i + 1, (double)(i * 5) / 100.0);
        put_file(path, body);
    }
    update(NULL);
    assert(providers.len == 16);
    assert(open_panel->rail_rows_count == 16);
    assert(atom_win_render(win) != NULL);
    assert(atom_geometry(open_panel->rail).h >= atom_widget_px(open_panel->rail, 16 * RAIL_ROW_H));

    atom_del(win);
    assert(open_panel == NULL);

    stop_agents();
    stop_agents(); /* double-stop must be safe */
    atom_shutdown();
    remove_tree(tmp);

}

static void test_sync_settings_and_merge_end_to_end(void)
{
    OWNED char *tmp = temp_dir();
    assert(tmp != NULL);
    OWNED char *dir = format("%s/tamlinux/agents/usage", tmp);
    OWNED char *sync_dir = format("%s/sync", tmp);
    assert(tam_fs_mkdir_p(dir, 0700));
    setenv("XDG_STATE_HOME", tmp, 1);
    setenv("TAMLINUX_AGENTS_OFFLINE", "1", 1);

    assert(atom_init() == 0);
    start_agents();

    const char *claude_json =
        "{\"id\":\"claude\",\"name\":\"Claude\",\"ready\":true,\"tierLabel\":\"max\","
        "\"todayPrompts\":10,\"todaySessions\":2,\"todayTotalTokens\":1000,"
        "\"totalPrompts\":100,\"totalSessions\":20,\"activeDays\":2,"
        "\"activeDates\":[\"2026-11-29\",\"2026-11-30\"],"
        "\"limits\":[{\"label\":\"Session (5-hour)\",\"percent\":0.42,\"resetsAt\":\"2099-01-01T12:00:00Z\"}],"
        "\"balance\":{\"remaining\":25.0,\"funded\":50.0,\"spent\":25.0,\"currency\":\"USD\"}}";
    const char *cursor_json =
        "{\"id\":\"cursor\",\"name\":\"Cursor\",\"ready\":true,\"scope\":\"device\","
        "\"tokensAvailable\":false,\"todayPrompts\":5,\"todaySessions\":1,"
        "\"totalPrompts\":20,\"totalSessions\":4,\"activeDays\":2}";
    OWNED char *p1 = format("%s/claude.json", dir);
    OWNED char *p2 = format("%s/cursor.json", dir);
    put_file(p1, claude_json);
    put_file(p2, cursor_json);

    /* Configure all four sync settings plus refreshIntervalSec clamping. */
    OWNED char *cfg_str = format(
        "{\"refreshIntervalSec\":10,\"syncMode\":\"On\",\"syncDir\":\"%s\","
        "\"syncFileName\":\"workstation-1\",\"syncDeviceId\":\"bosgame\"}",
        sync_dir);
    tam_jtree *cfg = tam_jtree_parse_strict(cfg_str, strlen(cfg_str), TAM_JTREE_OBJECT);
    assert(cfg != NULL);
    update(cfg);
    assert(refresh_interval_sec == MIN_REFRESH_SEC);
    assert(sync_status == NULL);

    /* Verify atomic 0600 local snapshot omits limits and balance. */
    OWNED char *local_snap = format("%s/workstation-1.json", sync_dir);
    struct stat st;
    assert(stat(local_snap, &st) == 0);
    assert((st.st_mode & 0777) == 0600);
    tam_jtree *snap_doc = tam_jtree_read_file(local_snap, AGENTS_JSON_LIMIT, TAM_JTREE_OBJECT, NULL);
    assert(snap_doc != NULL);
    assert(!strcmp(tam_jtree_str(snap_doc, "deviceId", ""), "bosgame"));
    tam_jtree *snap_claude = tam_jtree_object_get(tam_jtree_object_get(snap_doc, "providers"), "claude");
    assert(snap_claude != NULL);
    assert(tam_jtree_object_get(snap_claude, "limits") == NULL);
    assert(tam_jtree_object_get(snap_claude, "balance") == NULL);
    tam_jtree_put(snap_doc);

    /* Drop a hidden dotfile (must be ignored) and a peer snapshot with
     * disjoint activeDates, prompt-only summing, and a remote-only provider. */
    OWNED char *dot_snap = format("%s/.syncthing.ghost.json", sync_dir);
    const char *ghost_json =
        "{\"deviceId\":\"ghost\",\"providers\":{\"ghost\":{\"providerName\":\"Ghost\","
        "\"todayPrompts\":99,\"totalPrompts\":99}}}";
    put_file(dot_snap, ghost_json);

    OWNED char *peer_snap = format("%s/toughbook.json", sync_dir);
    const char *peer_json =
        "{\"deviceId\":\"toughbook\",\"providers\":{"
        "\"claude\":{\"providerName\":\"Claude\",\"scope\":\"device\","
        "\"todayPrompts\":7,\"todaySessions\":1,\"todayTotalTokens\":500,"
        "\"totalPrompts\":40,\"totalSessions\":8,\"activeDays\":2,"
        "\"activeDates\":[\"2026-11-27\",\"2026-11-28\"]},"
        "\"cursor\":{\"providerName\":\"Cursor\",\"scope\":\"device\","
        "\"tokensAvailable\":false,\"todayPrompts\":9,\"todaySessions\":2,"
        "\"totalPrompts\":30,\"totalSessions\":6,\"activeDays\":3},"
        "\"antigravity\":{\"providerName\":\"Antigravity\",\"scope\":\"device\","
        "\"tokensAvailable\":false,\"todayPrompts\":3,\"todaySessions\":1,"
        "\"totalPrompts\":12,\"totalSessions\":4,\"activeDays\":1}}}";
    put_file(peer_snap, peer_json);

    /* Offline agents_refresh picks up the new peer snapshot without local edits. */
    agents_refresh();
    assert(providers.len == 3);
    const struct provider *p_claude = NULL, *p_cursor = NULL, *p_agy = NULL;
    for (size_t i = 0; i < providers.len; i++) {
        const struct provider *p = provider_at(i);
        assert(strcmp(p->id, "ghost") != 0);
        if (!strcmp(p->id, "claude")) p_claude = p;
        if (!strcmp(p->id, "cursor")) p_cursor = p;
        if (!strcmp(p->id, "antigravity")) p_agy = p;
    }
    assert(p_claude && p_claude->sync_enabled && p_claude->sync_device_count == 2);
    assert(p_claude->today_prompts == 17 && p_claude->total_prompts == 140);
    assert(p_claude->active_days == 4); /* union of 4 distinct dates */
    assert(p_claude->limits.len == 1); /* local limits preserved */
    assert(p_cursor && !p_cursor->tokens_available);
    assert(p_cursor->today_prompts == 14 && p_cursor->total_prompts == 50);
    assert(p_agy && p_agy->sync_enabled && p_agy->total_prompts == 12);

    /* Disabling a remote-only provider hides it. */
    OWNED char *cfg_dis_str = format(
        "{\"syncMode\":\"On\",\"syncDir\":\"%s\",\"syncFileName\":\"workstation-1\","
        "\"syncDeviceId\":\"bosgame\",\"providers\":{\"antigravity\":{\"enabled\":false}}}",
        sync_dir);
    tam_jtree *cfg_dis = tam_jtree_parse_strict(cfg_dis_str, strlen(cfg_dis_str), TAM_JTREE_OBJECT);
    update(cfg_dis);
    tam_jtree_put(cfg_dis);
    assert(providers.len == 2);

    /* Turning syncMode off restores local-only totals. */
    tam_jtree *cfg_off = tam_jtree_parse_strict("{\"syncMode\":\"Off\"}", 18, TAM_JTREE_OBJECT);
    update(cfg_off);
    tam_jtree_put(cfg_off);
    tam_jtree_put(cfg);
    assert(providers.len == 2);
    const struct provider *local_claude = provider_at(0);
    assert(!strcmp(local_claude->id, "claude") && !local_claude->sync_enabled);
    assert(local_claude->total_prompts == 100);

    stop_agents();
    atom_shutdown();
    remove_tree(tmp);

}

static void test_absent_failed_and_stale_providers(void)
{
    OWNED char *tmp = temp_dir();
    assert(tmp != NULL);
    OWNED char *dir = format("%s/tamlinux/agents/usage", tmp);
    assert(tam_fs_mkdir_p(dir, 0700));
    setenv("XDG_STATE_HOME", tmp, 1);
    setenv("TAMLINUX_AGENTS_OFFLINE", "1", 1);

    assert(atom_init() == 0);
    start_agents();

    /* Absent/empty provider (zero stats and no limits/balance) stays hidden. */
    OWNED char *p_empty = format("%s/empty.json", dir);
    put_file(p_empty,
        "{\"id\":\"empty\",\"name\":\"Empty\",\"ready\":false,\"totalPrompts\":0,\"limits\":[]}");
    update(NULL);
    assert(!visible());

    atom_widget *win = atom_win_offscreen(PANEL_WIDTH, 500, 120);
    assert(win != NULL);
    assert(build(win));
    assert(open_panel->rail_rows_count == 0);
    assert(open_panel->refresh_btn == NULL);
    assert(atom_win_render(win) != NULL);

    /* Failed/unauthenticated provider with local stats + stale limits provider. */
    OWNED char *p_fail = format("%s/claude.json", dir);
    put_file(p_fail,
        "{\"id\":\"claude\",\"name\":\"Claude\",\"ready\":true,\"tierLabel\":\"max\","
        "\"usageStatusText\":\"Sign in required\",\"authHelpText\":\"Run claude login.\","
        "\"totalPrompts\":15,\"todayPrompts\":2,\"limits\":[]}");
    OWNED char *p_stale = format("%s/codex.json", dir);
    put_file(p_stale,
        "{\"id\":\"codex\",\"name\":\"Codex\",\"ready\":true,\"tierLabel\":\"pro\","
        "\"limitsStale\":true,\"limitsUpdatedAt\":\"2026-12-06T12:00:00Z\","
        "\"totalPrompts\":30,\"limits\":["
        "{\"label\":\"Session (5-hour)\",\"percent\":0.80,\"resetsAt\":\"2020-01-01T00:00:00Z\"},"
        "{\"label\":\"Weekly (7-day)\",\"percent\":0.55,\"resetsAt\":\"2099-01-01T00:00:00Z\"}]}");

    update(NULL);
    assert(visible());
    assert(providers.len == 2);

    /* Expired window was dropped from codex while unexpired window remains. */
    const struct provider *p_claude = provider_at(0);
    const struct provider *p_codex = provider_at(1);
    assert(!strcmp(p_claude->id, "claude") && !strcmp(p_claude->usage_status, "Sign in required"));
    assert(!strcmp(p_claude->auth_help, "Run claude login."));
    assert(!strcmp(p_codex->id, "codex") && p_codex->limits_stale && p_codex->limits.len == 1);
    assert(atom_win_render(win) != NULL);

    /* Switch to codex (stale limits) and render cleanly. */
    agents_next();
    assert(!strcmp(selected_provider(NULL)->id, "codex"));
    assert(open_panel->refresh_btn != NULL);
    assert(!atom_disabled_get(open_panel->refresh_btn));
    update_job = (tam_exec_proc_t *)(uintptr_t)1;
    sync_refresh_button(open_panel);
    assert(atom_disabled_get(open_panel->refresh_btn));
    assert(atom_win_render(win) != NULL);
    update_job = NULL;
    sync_refresh_button(open_panel);
    assert(!atom_disabled_get(open_panel->refresh_btn));
    assert(atom_win_render(win) != NULL);

    atom_del(win);
    stop_agents();
    atom_shutdown();
    remove_tree(tmp);

}

/* A timer that fires starts one other, not two (B1). */
static void test_one_timer(void)
{
    ONE_TIMER(schedule_update());
    ONE_TIMER(schedule_update());
    applet_timer_stop(&due_timer);
    int evaluated = 0;
    assert(MAX(0, ++evaluated) == 1 && evaluated == 1);
    assert(MIN(9, ++evaluated) == 2 && evaluated == 2);
    assert(CLAMP(++evaluated, 0, 9) == 3 && evaluated == 3);
}

static void test_remaining_and_color(void)
{
    assert(window_period("Session (5-hour)") == LIMIT_PERIOD_SHORT);
    assert(window_period("5h window") == LIMIT_PERIOD_SHORT);
    assert(window_period("Gemini (5-hour)") == LIMIT_PERIOD_SHORT);
    assert(window_period("120m window") == LIMIT_PERIOD_SHORT);
    assert(window_period("Weekly (7-day)") == LIMIT_PERIOD_WEEKLY);
    assert(window_period("Weekly") == LIMIT_PERIOD_WEEKLY);
    assert(window_period("Monthly (billing cycle)") == LIMIT_PERIOD_MONTHLY);
    assert(window_period("API usage (billing cycle)") == LIMIT_PERIOD_MONTHLY);
    assert(window_period("30-day") == LIMIT_PERIOD_MONTHLY);
    assert(window_period("Allowance") == LIMIT_PERIOD_OTHER);

    /* Color ramp anchors: bright green >= 60%, green->yellow 60%->20%, yellow->red 20%->0%. */
    char hex[8];
    remaining_color_hex(100.0, hex); assert(!strcmp(hex, "#00e676"));
    remaining_color_hex(60.0, hex);  assert(!strcmp(hex, "#00e676"));
    remaining_color_hex(40.0, hex);  assert(!strcmp(hex, "#80de3b"));
    remaining_color_hex(20.0, hex);  assert(!strcmp(hex, "#ffd600"));
    remaining_color_hex(10.0, hex);  assert(!strcmp(hex, "#ff8015"));
    remaining_color_hex(0.0, hex);   assert(!strcmp(hex, "#ff2a2a"));
    remaining_color_hex(-5.0, hex);  assert(!strcmp(hex, "#ff2a2a"));
    remaining_color_hex(120.0, hex); assert(!strcmp(hex, "#00e676"));

    /* 5-agent scenario matching live bosgame records (lowest remaining in shortest period,
     * including weekly-only stale and monthly-only agents). */
    const char *docs[] = {
        "{\"id\":\"antigravity\",\"name\":\"Antigravity\",\"limits\":["
            "{\"label\":\"Gemini (Weekly)\",\"percent\":0.0694,\"resetsAt\":\"2099-01-01T00:00:00Z\"},"
            "{\"label\":\"Gemini (5-hour)\",\"percent\":0.1615,\"resetsAt\":\"2099-01-01T00:00:00Z\"},"
            "{\"label\":\"Claude & GPT (Weekly)\",\"percent\":0,\"resetsAt\":\"\"},"
            "{\"label\":\"Claude & GPT (5-hour)\",\"percent\":0,\"resetsAt\":\"\"}]}",
        "{\"id\":\"claude\",\"name\":\"Claude\",\"limits\":["
            "{\"label\":\"Session (5-hour)\",\"percent\":0.33,\"resetsAt\":\"2099-01-01T00:00:00Z\"},"
            "{\"label\":\"Weekly (7-day)\",\"percent\":0.17,\"resetsAt\":\"2099-01-01T00:00:00Z\"}]}",
        "{\"id\":\"codex\",\"name\":\"Codex\",\"limits\":["
            "{\"label\":\"5h window\",\"percent\":0,\"resetsAt\":\"2099-01-01T00:00:00Z\"},"
            "{\"label\":\"Weekly (7-day)\",\"percent\":0,\"resetsAt\":\"2099-01-01T00:00:00Z\"}]}",
        "{\"id\":\"cursor\",\"name\":\"Grok Build\",\"limits\":["
            "{\"label\":\"Monthly (billing cycle)\",\"percent\":0.5431,\"resetsAt\":\"2099-01-01T00:00:00Z\"},"
            "{\"label\":\"Auto usage (billing cycle)\",\"percent\":0.5038,\"resetsAt\":\"2099-01-01T00:00:00Z\"},"
            "{\"label\":\"API usage (billing cycle)\",\"percent\":1.0,\"resetsAt\":\"2099-01-01T00:00:00Z\"}]}",
        "{\"id\":\"muse\",\"name\":\"Muse\",\"limitsStale\":true,\"limits\":["
            "{\"label\":\"Weekly\",\"percent\":0.01,\"resetsAt\":\"2099-01-01T00:00:00Z\"}]}",
    };
    const int64_t now = parse_iso_ms("2026-12-29T14:00:00Z");
    tam_vec_t list = TAM_VEC_INIT(struct provider *);
    for (size_t i = 0; i < TAM_ARRAY_LEN(docs); i++) {
        tam_jtree *doc = tam_jtree_parse_strict(docs[i], strlen(docs[i]), TAM_JTREE_OBJECT);
        assert(doc != NULL);
        struct provider *p = provider_build(doc, NULL, 0, now);
        assert(p != NULL);
        TAM_VEC_PUSH(&list, struct provider *, p);
        tam_jtree_put(doc);
    }
    double rem = 0.0, avg = 0.0;
    size_t count = 0;
    assert(provider_remaining_pct(*TAM_VEC_GET(&list, struct provider *, 0), &rem) && fabs(rem - 83.85) < 1e-4);
    assert(provider_remaining_pct(*TAM_VEC_GET(&list, struct provider *, 1), &rem) && fabs(rem - 67.00) < 1e-4);
    assert(provider_remaining_pct(*TAM_VEC_GET(&list, struct provider *, 2), &rem) && fabs(rem - 100.00) < 1e-4);
    assert(provider_remaining_pct(*TAM_VEC_GET(&list, struct provider *, 3), &rem) && fabs(rem - 0.00) < 1e-4);
    assert(provider_remaining_pct(*TAM_VEC_GET(&list, struct provider *, 4), &rem) && fabs(rem - 99.00) < 1e-4);
    assert(aggregate_remaining_pct(&list, &avg, &count));
    assert(count == 5 && fabs(avg - 69.97) < 1e-4);
    remaining_color_hex(avg, hex);
    assert(!strcmp(hex, "#00e676"));

    /* Over-100% used clamps to 0% remaining; no-limits agent is skipped. */
    const char *extra = "{\"id\":\"over\",\"name\":\"Over\",\"limits\":["
        "{\"label\":\"5h window\",\"percent\":1.25,\"resetsAt\":\"2099-01-01T00:00:00Z\"}]}";
    const char *nolim = "{\"id\":\"nolim\",\"name\":\"NoLim\",\"totalPrompts\":3,\"limits\":[]}";
    tam_jtree *d_over = tam_jtree_parse_strict(extra, strlen(extra), TAM_JTREE_OBJECT);
    tam_jtree *d_nolim = tam_jtree_parse_strict(nolim, strlen(nolim), TAM_JTREE_OBJECT);
    struct provider *p_over = provider_build(d_over, NULL, 0, now);
    struct provider *p_nolim = provider_build(d_nolim, NULL, 0, now);
    assert(provider_remaining_pct(p_over, &rem) && fabs(rem - 0.0) < 1e-6);
    assert(!provider_remaining_pct(p_nolim, &rem));
    TAM_VEC_PUSH(&list, struct provider *, p_over);
    TAM_VEC_PUSH(&list, struct provider *, p_nolim);
    assert(aggregate_remaining_pct(&list, &avg, &count));
    assert(count == 6 && fabs(avg - (349.85 / 6.0)) < 1e-4);
    remaining_color_hex(avg, hex);
    assert(strcmp(hex, "#00e676") != 0 && strcmp(hex, "#ffd600") != 0); /* below 60%: yellow-green blend */
    tam_jtree_put(d_over);
    tam_jtree_put(d_nolim);

    /* Threshold boundaries on 5 agents: 300/500 = 60%, 299/500 = 59.8%, 100/500 = 20%, 99/500 = 19.8%. */
    char c300[8], c299[8], c100[8], c099[8];
    remaining_color_hex(300.0 / 5.0, c300);
    remaining_color_hex(299.0 / 5.0, c299);
    remaining_color_hex(100.0 / 5.0, c100);
    remaining_color_hex(99.0 / 5.0, c099);
    assert(!strcmp(c300, "#00e676"));
    assert(strcmp(c299, "#00e676") != 0);
    assert(!strcmp(c100, "#ffd600"));
    assert(strcmp(c099, "#ffd600") != 0);

    for (size_t i = 0; i < list.len; i++) {
        provider_free(*TAM_VEC_GET(&list, struct provider *, i));
    }
    tam_vec_free(&list);
}

int main(void)
{
    test_formatting();
    test_remaining_and_color();
    test_one_timer();
    test_sync_aggregation();
    test_lifecycle_and_panel();
    test_sync_settings_and_merge_end_to_end();
    test_absent_failed_and_stale_providers();
    return 0;
}
