/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The calendar panel of the clock. The dock shows the clock, fetches the
 * events and counts down to the next one; this reads the cache it writes and
 * edits local.ics through manage-event.lua. */
#include "applet.h"
#include "calendar.h"
#include "forecast-io.h"
#include "text.h"

#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#include <atom/loop.h>
#include <atom/ui.h>
#include <tam_proc.h>
#include <tam_uni.h>

#define CLOCK_ID "fred.clock"

struct agenda {
    atom_widget *root, *content;
    tam_date_t today, day, month;
    unsigned week_start;
    bool focus_day;
    int focus_nav;
    char *account;
    int birth_year, expectancy;
    enum { EDIT_NONE, EDIT_LIFE, EDIT_EVENT, EDIT_SETTINGS } editing;
    enum {
        PENDING_NONE, PENDING_LIFE, PENDING_CLEAR, PENDING_DAY,
        PENDING_SETTINGS, PENDING_TODAY, PENDING_CLOSE,
        PENDING_TOGGLE_YEAR, PENDING_TOGGLE_LIFE, PENDING_TOGGLE_WEEKS
    } pending;
    int pending_day_offset;
    enum { PICK_NONE, PICK_MONTH, PICK_YEAR } picker;
    int year_page_start;
    bool show_year_bar, show_life_bar, show_week_numbers;
    bool stale, all_day;
    int64_t year_press, life_press;
    atom_widget *title, *start, *end, *location, *times, *born, *span;
    char *f_title, *f_start, *f_end, *f_location, *f_born, *f_span;
    char *message, *delete_uid;
};

static struct agenda *open_agenda;
static tam_jtree *clock_entry, *cache;
static tam_watch_t *watcher;
static char *cache_dir, *local_ics;
static bool offline;
/* Process slots live outside the panel, so a save finishes after it closes. */
static tam_exec_proc_t *manage, *notice, *journal;
static char *manage_title, *manage_text;

static bool render_agenda(struct agenda *agenda);
static int current_year(struct agenda *agenda);

static tam_jtree *cached_events(void) {
    return calendar_member(cache, "events");
}

static void *zeroed(size_t size) {
    void *memory = calloc(1, size);
    if (memory == NULL) {
        abort();
    }
    return memory;
}

/* Run args in an environment that holds only PATH and env_keys. */
static tam_exec_proc_t *run(const char *const env_keys[], const char *const args[],
    int deadline, tam_exec_done_fn done) {
    char **env = tam_env_closed(env_keys);
    if (env == NULL) {
        return NULL;
    }
    tam_vec_t argv = TAM_VEC_INIT(const char *);
    for (size_t i = 0; env[i] != NULL; i++) {
        TAM_VEC_PUSH(&argv, const char *, env[i]);
    }
    for (size_t i = 0; args[i] != NULL; i++) {
        TAM_VEC_PUSH(&argv, const char *, args[i]);
    }
    TAM_VEC_PUSH(&argv, const char *, NULL);
    const tam_exec_opts_t opts = {.timeout_ms = deadline, .max_output = 65536};
    tam_exec_proc_t *job = tam_exec_start(atom_main_loop(), argv.data, &opts, done, NULL);
    tam_vec_free(&argv);
    tam_env_free(env);
    return job;
}

static void finish_job(tam_exec_proc_t **job) {
    if (*job != NULL) {
        CLEAR(job, tam_exec_finish);
    }
}

/* The first 200 characters. */
static char *clip(const char *text) {
    if (text == NULL || !tam_utf8_valid(text, strlen(text))) {
        return strdup("");
    }
    size_t n = 0, characters = 0;
    while (text[n] != '\0') {
        if (((unsigned char)text[n] & 0xc0) != 0x80 && characters++ == 200) {
            break;
        }
        n++;
    }
    return strndup(text, n);
}

static void notice_done(tam_exec_result_t *result, void *data) {
    (void)result;
    (void)data;
    finish_job(&notice);
}

static void notify(const char *title, const char *message) {
    OWNED char *command = forecast_helper("tam-notification-send");
    if (command == NULL || notice != NULL) {
        return;
    }
    OWNED char *head = clip(title);
    OWNED char *body = clip(message);
    static const char *const keys[] = { "HOME", "XDG_RUNTIME_DIR", "WAYLAND_DISPLAY",
        "DBUS_SESSION_BUS_ADDRESS", NULL };
    const char *const args[] = { command, head, body, NULL };
    notice = run(keys, args, 10000, notice_done);
}

static void refresh(void) {
    if (open_agenda == NULL) {
        return;
    }
    /* Never pull a form out from under the person typing in it. */
    if (open_agenda->editing != EDIT_NONE) {
        open_agenda->stale = true;
    } else {
        render_agenda(open_agenda);
    }
}

static void read_cache(void) {
    tam_jtree_put(cache);
    cache = calendar_read_cache(cache_dir);
}

static void cache_changed(int id, unsigned what, void *data) {
    (void)id;
    (void)what;
    (void)data;
    read_cache();
    refresh();
}

static void set_message(struct agenda *agenda, const char *text) {
    free(agenda->message);
    agenda->message = text != NULL ? strdup(text) : NULL;
}

static void manage_done(tam_exec_result_t *result, void *data) {
    (void)data;
    const bool ok = result->exit_code == 0;
    finish_job(&manage);
    if (ok) {
        notify(manage_title, manage_text);
        applet_changed();
    } else {
        notify("Calendar", "The local calendar could not be updated.");
    }
    if (open_agenda != NULL) {
        set_message(open_agenda, ok ? NULL : "The local calendar could not be updated.");
        refresh();
    }
    CLEAR(&manage_title, free);
    CLEAR(&manage_text, free);
}

/* tail is what follows manage-event.lua, or NULL when the form is no good. */
static bool start_manage(struct agenda *agenda, char *const *tail, const char *title,
    const char *text) {
    OWNED char *script = tam_plugin_helper(CLOCK_ID, "manage-event.lua");
    /* It reads and writes feeds with the dock's fetcher. */
    OWNED char *fetcher = tam_plugin_helper(CLOCK_ID, "fetch-events.lua");
    const char *problem = offline ? "Event editing is off while offline." :
        manage != NULL ? "Another calendar update is in progress." :
        script == NULL || fetcher == NULL ? "The calendar helper is not installed." :
        tail == NULL ? "Check the title and the times (HH:MM)." : NULL;
    if (problem != NULL) {
        set_message(agenda, problem);
        if (manage != NULL) {
            notify("Calendar Busy", "Another calendar update is in progress");
        }
        return false;
    }
    OWNED char *library = format("TAM_CLOCK_FETCH=%s", fetcher);
    tam_vec_t argv = TAM_VEC_INIT(const char *);
    TAM_VEC_PUSH(&argv, const char *, library);
    TAM_VEC_PUSH(&argv, const char *, "/usr/bin/lua5.5");
    TAM_VEC_PUSH(&argv, const char *, script);
    for (size_t i = 0; tail[i] != NULL; i++) {
        TAM_VEC_PUSH(&argv, const char *, tail[i]);
    }
    TAM_VEC_PUSH(&argv, const char *, NULL);
    static const char *const keys[] = { "HOME", "TZ", "LANG", "XDG_CONFIG_HOME",
        "XDG_CACHE_HOME", NULL };
    manage = library != NULL ? run(keys, argv.data, 20000, manage_done) : NULL;
    tam_vec_free(&argv);
    if (manage == NULL) {
        set_message(agenda, "The calendar helper could not be started.");
        return false;
    }
    free(manage_title);
    free(manage_text);
    manage_title = strdup(title);
    manage_text = strdup(text);
    set_message(agenda, NULL);
    return true;
}

static void journal_done(tam_exec_result_t *result, void *data) {
    (void)data;
    const bool failed = result->exit_code != 0;
    finish_job(&journal);
    if (failed) {
        notify("Journal", "The journal terminal could not be started.");
    }
}

static const char *const journal_env[] = {
    "HOME", "TZ", "LANG", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME",
    "XDG_CACHE_HOME", "XDG_RUNTIME_DIR", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS",
    "TAMLINUX_BIN", "TAM_JOURNAL_DIR", NULL
};

static void open_journal(struct agenda *agenda, bool quick) {
    char day[11];
    calendar_key(agenda->day, day);
    OWNED char *command = forecast_helper("tam-launch-journal");
    const char *tail[4];
    if (offline || journal != NULL || command == NULL ||
        !calendar_journal_args(day, quick, tail)) {
        return;
    }
    const char *args[] = { command, tail[0], tail[1], tail[2], NULL };
    journal = run(journal_env, args, 10000, journal_done);
    if (journal == NULL) {
        notify("Journal", "The journal terminal could not be started.");
        return;
    }
    applet_panel_close();
}

static const char *const open_env[] = {
    "HOME", "LANG", "XDG_RUNTIME_DIR", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS",
    "XDG_CURRENT_DESKTOP", "XDG_SESSION_TYPE", "XDG_DATA_HOME", "XDG_DATA_DIRS",
    "XDG_CONFIG_HOME", "XDG_CONFIG_DIRS", "TAM_PANE_SOCKET", NULL
};

static void open_meeting(atom_widget *button, void *data) {
    (void)data;
    const char *url = atom_data_get(button);
    if (!calendar_meeting_url_ok(url)) {
        return;
    }
    /* Previews substitute a recorder so they never start a browser. */
    const char *fixture = getenv("TAM_DOCK_TEST_OPEN");
    const char *command = fixture != NULL && *fixture == '/' ? fixture : "/usr/bin/xdg-open";
    /* Detached, because a browser started by xdg-open outlives any deadline. */
    char **env = tam_env_closed(open_env);
    if (env == NULL) {
        return;
    }
    tam_vec_t argv = TAM_VEC_INIT(const char *);
    for (size_t i = 0; env[i] != NULL; i++) {
        TAM_VEC_PUSH(&argv, const char *, env[i]);
    }
    TAM_VEC_PUSH(&argv, const char *, command);
    TAM_VEC_PUSH(&argv, const char *, url);
    TAM_VEC_PUSH(&argv, const char *, NULL);
    if (tam_spawn_detached(argv.data) != 0) {
        notify("Calendar", "The meeting link could not be opened.");
    }
    tam_vec_free(&argv);
    tam_env_free(env);
}

static tam_date_t first_day(tam_date_t date) {
    date.day = 1;
    return date;
}

static bool is_same_day(tam_date_t a, tam_date_t b) {
    return tam_date_cmp(a, b) == 0;
}


static void select_day_offset(struct agenda *agenda, int offset)
{
	tam_date_t day;
	if (tam_date_add_days(agenda->month, offset, &day) == 0) {
		agenda->focus_day = true;
		agenda->day = day;
		agenda->month = first_day(day);
		render_agenda(agenda);
	}
}

static void step_months(struct agenda *agenda, int delta)
{
	tam_date_t day = agenda->today;
	if (delta && tam_date_add_months(agenda->month, delta, &day) != 0)
		return;
	agenda->focus_nav = delta < 0 ? -1 : delta > 0 ? 1 : 0;
	agenda->day = day;
	agenda->month = first_day(day);
	render_agenda(agenda);
}

static void move_month(atom_widget *button, void *data)
{
	step_months(data, (int)(intptr_t)atom_data_get(button));
}

struct accounts {
	size_t count;
	char *names[];
};

static bool has_account(const struct accounts *accounts, const char *name)
{
	for (size_t i = 1; i < accounts->count; i++)
		if (!strcmp(accounts->names[i], name))
			return true;
	return false;
}

static void set_account(atom_widget *dropdown, void *data)
{
	struct agenda *agenda = data;
	const struct accounts *accounts = atom_data_get(dropdown);
	size_t index = atom_dropdown_selected_get(dropdown);
	free(agenda->account);
	agenda->account = index > 0 && index < accounts->count ?
		strdup(accounts->names[index]) : NULL;
	render_agenda(agenda);
}

static void drop_accounts(struct accounts *accounts)
{
	for (size_t i = 0; i < accounts->count; i++)
		free(accounts->names[i]);
	free(accounts);
}

static void free_accounts(atom_widget *dropdown, void *data)
{
	(void)dropdown;
	drop_accounts(data);
}

static bool account_matches(struct agenda *agenda, tam_jtree *event)
{
	return !agenda->account || !strcmp(agenda->account, calendar_string(event, "account", ""));
}

/* ---- Settings written back through the dock: week start and the life bar. */
static bool save_values(struct agenda *agenda, tam_jtree *values)
{
	bool saved = applet_save(values);
	tam_jtree_put(values);
	if (!saved)
		set_message(agenda, "Could not save the calendar settings.");
	return saved;
}

static void set_week_start(struct agenda *agenda, unsigned next)
{
	static const char *const names[] = { "sunday", "monday" };
	next = next ? 1 : 0;
	if (agenda->week_start == next)
		return;
	tam_jtree *values = tam_jtree_new_object();
	tam_jtree_object_add(values, "weekStartDay", tam_jtree_new_string(names[next]));
	/* Applied here as well, so the grid follows even without a layout entry. */
	save_values(agenda, values);
	agenda->week_start = next;
	render_agenda(agenda);
}

static void toggle_week_start(struct agenda *agenda)
{
	set_week_start(agenda, agenda->week_start == 1 ? 0 : 1);
}

static void save_form(struct agenda *agenda)
{
	struct { atom_widget **widget; char **text; } fields[] = {
		{ &agenda->title, &agenda->f_title }, { &agenda->start, &agenda->f_start },
		{ &agenda->end, &agenda->f_end }, { &agenda->location, &agenda->f_location },
		{ &agenda->born, &agenda->f_born }, { &agenda->span, &agenda->f_span },
	};
	for (size_t i = 0; i < TAM_ARRAY_LEN(fields); i++) {
		if (*fields[i].widget) {
			free(*fields[i].text);
			*fields[i].text = strdup(atom_entry_text_get(*fields[i].widget));
		}
		*fields[i].widget = NULL;
	}
	agenda->times = NULL;
}

static void clear_form(struct agenda *agenda)
{
	CLEAR(&agenda->f_title, free);
	CLEAR(&agenda->f_start, free);
	CLEAR(&agenda->f_end, free);
	CLEAR(&agenda->f_location, free);
	CLEAR(&agenda->f_born, free);
	CLEAR(&agenda->f_span, free);
	agenda->all_day = false;
}

static void end_editing(struct agenda *agenda)
{
	save_form(agenda);
	clear_form(agenda);
	agenda->editing = EDIT_NONE;
	agenda->stale = false;
	render_agenda(agenda);
}

static void cancel_editing(atom_widget *widget, void *data)
{
	(void)widget;
	end_editing(data);
}

static void edit_life(struct agenda *agenda)
{
	save_form(agenda);
	clear_form(agenda);
	agenda->f_born = agenda->birth_year > 0 ? format("%d", agenda->birth_year) : strdup("");
	agenda->f_span = format("%d", agenda->expectancy);
	agenda->editing = EDIT_LIFE;
	set_message(agenda, NULL);
	render_agenda(agenda);
}

static void edit_life_button(atom_widget *widget, void *data)
{
	(void)widget;
	edit_life(data);
}

static int current_year(struct agenda *agenda)
{
	return (int)agenda->today.year;
}

static void commit_life(atom_widget *widget, void *data)
{
	(void)widget;
	struct agenda *agenda = data;
	if (!agenda->born || !agenda->span)
		return;
	tam_jtree *born_text = tam_jtree_new_string(atom_entry_text_get(agenda->born));
	tam_jtree *span_text = tam_jtree_new_string(atom_entry_text_get(agenda->span));
	int born = calendar_birth_year(born_text, current_year(agenda));
	int span = calendar_life_expectancy(span_text);
	tam_jtree_put(born_text);
	tam_jtree_put(span_text);
	if (born != agenda->birth_year || span != agenda->expectancy) {
		tam_jtree *values = tam_jtree_new_object();
		tam_jtree_object_add(values, "birthYear", tam_jtree_new_int(born));
		tam_jtree_object_add(values, "lifeExpectancy", tam_jtree_new_int(span));
		if (save_values(agenda, values)) {
			agenda->birth_year = born;
			agenda->expectancy = span;
		}
	}
	end_editing(agenda);
}

/* The expectancy stays, so a later birth year brings back the person's own span. */
static void clear_life(struct agenda *agenda)
{
	if (agenda->birth_year <= 0)
		return;
	tam_jtree *values = tam_jtree_new_object();
	tam_jtree_object_add(values, "birthYear", tam_jtree_new_int(0));
	if (save_values(agenda, values))
		agenda->birth_year = 0;
	end_editing(agenda);
}

static void clear_life_button(atom_widget *widget, void *data)
{
	(void)widget;
	clear_life(data);
}

static void toggle_settings(struct agenda *agenda);
static void go_today(struct agenda *agenda);
static void toggle_year_bar(struct agenda *agenda);
static void toggle_life_bar(struct agenda *agenda);
static void toggle_week_numbers(struct agenda *agenda);

/* Canvas presses cannot delete the canvas they arrive on; act after them. */
static void run_pending(void *unused)
{
	(void)unused;
	struct agenda *agenda = open_agenda;
	if (!agenda)
		return;
	int pending = agenda->pending;
	agenda->pending = PENDING_NONE;
	if (pending == PENDING_LIFE)
		edit_life(agenda);
	else if (pending == PENDING_CLEAR)
		clear_life(agenda);
	else if (pending == PENDING_DAY)
		select_day_offset(agenda, agenda->pending_day_offset);
	else if (pending == PENDING_SETTINGS)
		toggle_settings(agenda);
	else if (pending == PENDING_TODAY)
		go_today(agenda);
	else if (pending == PENDING_CLOSE)
		applet_panel_close();
	else if (pending == PENDING_TOGGLE_YEAR)
		toggle_year_bar(agenda);
	else if (pending == PENDING_TOGGLE_LIFE)
		toggle_life_bar(agenda);
	else if (pending == PENDING_TOGGLE_WEEKS)
		toggle_week_numbers(agenda);
}

static atom_color cal_with_alpha(atom_color c, uint8_t a)
{
	return ((atom_color)a << 24) | (c & 0x00ffffffu);
}

struct bar_data { struct agenda *agenda; bool life; bool active; };

static void draw_progress(atom_widget *canvas, struct atom_surface *s, struct atom_rect a, void *data)
{
	struct bar_data *bar = data;
	struct agenda *agenda = bar->agenda;
	double done = bar->life ?
		(agenda->birth_year > 0
			? calendar_life_progress(current_year(agenda) - agenda->birth_year, agenda->expectancy)
			: 0.0) :
		calendar_year_progress(current_year(agenda), agenda->today.month,
			agenda->today.day);
	int h = MIN(a.h, atom_widget_px(canvas, 6));
	struct atom_rect track = { a.x, a.y + (a.h - h) / 2, a.w, h };
	atom_color fg = atom_widget_color(canvas, "fg");
	atom_color track_col = bar->active ? atom_widget_color(canvas, "grid") : cal_with_alpha(fg, 24);
	atom_color fill_col = bar->active ? atom_widget_color(canvas, "accent") : cal_with_alpha(fg, 72);
	atom_draw_rrect(s, track, h / 2, track_col);
	track.w = (int)(a.w * done + 0.5);
	if (track.w > 0)
		atom_draw_rrect(s, track, h / 2, fill_col);
}

static bool progress_input(atom_widget *canvas, const struct atom_canvas_input *in, void *data)
{
	(void)canvas;
	struct bar_data *bar = data;
	struct agenda *agenda = bar->agenda;
	if (in->type != ATOM_CANVAS_PRESS || in->button != ATOM_POINTER_LEFT)
		return false;
	int64_t now = tam_monotonic_ms() * 1000, *last = bar->life ? &agenda->life_press : &agenda->year_press;
	bool twice = now - *last < 400 * 1000;
	*last = twice ? 0 : now;
	if (twice && agenda->pending == PENDING_NONE && agenda->editing == EDIT_NONE) {
		agenda->pending = bar->life ? PENDING_CLEAR : PENDING_LIFE;
		atom_loop_defer(atom_main_loop(), run_pending, NULL);
	}
	return true;
}

static void free_bar(atom_widget *widget, void *data)
{
	(void)widget;
	free(data);
}

static void progress_row(atom_widget *parent, struct agenda *agenda, bool life, bool active)
{
	atom_widget *row = atom_box_add(parent, ATOM_HORIZONTAL);
	if (!row)
		return;
	atom_box_spacing_set(row, 8);
	atom_widget *name = applet_button(row, life ? "LIFE" : "YEAR", edit_life_button, agenda);
	atom_style(name, active ? "flat" : "muted");
	atom_tooltip_set(name, life ? "Memento Mori. Click to change or hide" :
		"Year progress. Click to add a life bar");
	struct bar_data *bar = zeroed(sizeof *bar);
	bar->agenda = agenda;
	bar->life = life;
	bar->active = active;
	atom_widget *canvas = atom_canvas_add(row, draw_progress, bar);
	if (!canvas || atom_on(canvas, ATOM_DESTROY, free_bar, bar) != 0) {
		atom_del(canvas);
		free(bar);
		return;
	}
	atom_expand(canvas, 1, 0);
	atom_min_size(canvas, 120, 18);
	atom_canvas_input_set(canvas, progress_input, bar);
	if (life)
		atom_tooltip_set(canvas, "Memento Mori");
	double done = life ?
		(agenda->birth_year > 0
			? calendar_life_progress(current_year(agenda) - agenda->birth_year, agenda->expectancy)
			: 0.0) :
		calendar_year_progress(current_year(agenda), agenda->today.month,
			agenda->today.day);
	OWNED char *percent = (life && agenda->birth_year <= 0)
		? strdup("—")
		: format("%d%%", (int)(done * 100 + 0.5));
	atom_widget *pl = atom_label_add(row, percent);
	if (pl && !active)
		atom_style(pl, "muted");
}

static atom_widget *labeled_entry(atom_widget *parent, const char *label, const char *text,
	const char *placeholder)
{
	atom_widget *row = atom_box_add(parent, ATOM_HORIZONTAL);
	atom_box_spacing_set(row, 6);
	atom_style(atom_label_add(row, label), "muted");
	atom_widget *entry = atom_entry_add(row);
	if (!entry)
		return NULL;
	atom_expand(entry, 1, 0);
	atom_entry_text_set(entry, text ? text : "");
	atom_entry_placeholder_set(entry, placeholder);
	return entry;
}

static void life_editor(atom_widget *parent, struct agenda *agenda)
{
	atom_widget *box = atom_box_add(parent, ATOM_VERTICAL);
	if (!box)
		return;
	atom_box_spacing_set(box, 4);
	atom_style(box, "card");
	atom_scope_key(box, 0, ATOM_KEY_ESC, cancel_editing, agenda);
	atom_style(atom_label_add(box, "Life bar"), "heading");
	atom_widget *about = atom_label_add(box,
		"Shows how much of a lifetime has passed: your age out of the age you set.");
	atom_label_wrap_set(about, true);
	atom_style(about, "muted");
	agenda->born = labeled_entry(box, "Born", agenda->f_born, "Birth year, such as 1980");
	agenda->span = labeled_entry(box, "Live to", agenda->f_span, "Age, 90 by default");
	if (agenda->born)
		atom_on(agenda->born, ATOM_ACTIVATED, commit_life, agenda);
	if (agenda->span)
		atom_on(agenda->span, ATOM_ACTIVATED, commit_life, agenda);
	atom_widget *buttons = atom_box_add(box, ATOM_HORIZONTAL);
	atom_box_spacing_set(buttons, 4);
	atom_style(applet_button(buttons, "Save", commit_life, agenda), "accent");
	if (agenda->birth_year > 0)
		applet_button(buttons, "Hide life bar", clear_life_button, agenda);
	applet_button(buttons, "Cancel", cancel_editing, agenda);
	atom_focus(agenda->born);
}

/* ---- Local events. */
static void open_event_form(struct agenda *agenda)
{
	if (offline)
		return;
	save_form(agenda);
	if (agenda->editing != EDIT_EVENT)
		clear_form(agenda);
	agenda->editing = EDIT_EVENT;
	set_message(agenda, NULL);
	render_agenda(agenda);
}

static void add_event_button(atom_widget *widget, void *data)
{
	(void)widget;
	struct agenda *agenda = data;
	if (agenda->editing == EDIT_EVENT)
		end_editing(agenda);
	else
		open_event_form(agenda);
}

static void toggle_all_day(atom_widget *button, void *data)
{
	struct agenda *agenda = data;
	agenda->all_day = !agenda->all_day;
	atom_style(button, agenda->all_day ? "accent" : NULL);
	atom_tooltip_set(button, agenda->all_day ? "All day: on" : "All day: off");
	if (agenda->times)
		atom_visible_set(agenda->times, !agenda->all_day);
}

static void submit_event(atom_widget *widget, void *data)
{
	(void)widget;
	struct agenda *agenda = data;
	char day[11];
	calendar_key(agenda->day, day);
	const char *title = agenda->title ? atom_entry_text_get(agenda->title) : NULL;
	char *argv[CALENDAR_ADD_WORDS];
	bool good = calendar_add_args(day, title, agenda->all_day,
		agenda->start ? atom_entry_text_get(agenda->start) : NULL,
		agenda->end ? atom_entry_text_get(agenda->end) : NULL,
		agenda->location ? atom_entry_text_get(agenda->location) : NULL, argv);
	OWNED char *summary = plain(title ? title : "", 4096);
	OWNED char *text = format("%s (%s)", summary ? summary : "", day);
	bool started = start_manage(agenda, good ? argv : NULL, "Event Added",
		text ? text : "");
	calendar_words_free(argv);
	if (!started) {
		render_agenda(agenda);
		return;
	}
	end_editing(agenda);
}

static void event_form(atom_widget *parent, struct agenda *agenda)
{
	atom_widget *box = atom_box_add(parent, ATOM_VERTICAL);
	if (!box)
		return;
	atom_box_spacing_set(box, 4);
	atom_scope_key(box, 0, ATOM_KEY_ESC, cancel_editing, agenda);
	char day[64];
	calendar_long_date(agenda->day, false, day, sizeof day);
	OWNED char *heading = format("New local event · %s", day);
	atom_style(atom_label_add(box, heading), "muted");
	agenda->title = labeled_entry(box, "Title", agenda->f_title, "What is happening");
	atom_widget *all_day = applet_button(box, "All day", toggle_all_day, agenda);
	atom_style(all_day, agenda->all_day ? "accent" : NULL);
	atom_tooltip_set(all_day, agenda->all_day ? "All day: on" : "All day: off");
	agenda->times = atom_box_add(box, ATOM_HORIZONTAL);
	atom_box_spacing_set(agenda->times, 6);
	agenda->start = labeled_entry(agenda->times, "From", agenda->f_start ? agenda->f_start : "09:00", "HH:MM");
	agenda->end = labeled_entry(agenda->times, "To", agenda->f_end ? agenda->f_end : "10:00", "HH:MM");
	atom_visible_set(agenda->times, !agenda->all_day);
	agenda->location = labeled_entry(box, "Where", agenda->f_location, "Location (optional)");
	atom_widget *entries[] = { agenda->title, agenda->start, agenda->end, agenda->location };
	for (size_t i = 0; i < TAM_ARRAY_LEN(entries); i++)
		if (entries[i])
			atom_on(entries[i], ATOM_ACTIVATED, submit_event, agenda);
	atom_widget *buttons = atom_box_add(box, ATOM_HORIZONTAL);
	atom_box_spacing_set(buttons, 4);
	atom_style(applet_button(buttons, "Save event", submit_event, agenda), "accent");
	applet_button(buttons, "Cancel", cancel_editing, agenda);
	atom_focus(agenda->title);
}

static void delete_answer(atom_widget *owner, bool accepted, void *data)
{
	(void)owner;
	struct agenda *agenda = data;
	OWNED char *uid = agenda->delete_uid;
	agenda->delete_uid = NULL;
	if (!accepted || !uid)
		return;
	OWNED char *option = format("--uid=%s", uid);
	char *const tail[] = { "delete", option, NULL };
	start_manage(agenda, option ? tail : NULL, "Event Deleted", "Local event removed");
	render_agenda(agenda);
}

static bool uid_ok(const char *uid)
{
	if (!uid)
		return false;
	size_t n = strlen(uid);
	if (!n || n > 255)
		return false;
	for (; *uid; uid++)
		if (!((*uid >= 'a' && *uid <= 'z') || (*uid >= 'A' && *uid <= 'Z') ||
		      (*uid >= '0' && *uid <= '9') || strchr("@._-", *uid)))
			return false;
	return true;
}

static void delete_event(atom_widget *button, void *data)
{
	struct agenda *agenda = data;
	const char *uid = atom_data_get(button);
	if (offline || !uid_ok(uid) || agenda->delete_uid)
		return;
	agenda->delete_uid = strdup(uid);
	if (atom_confirm(agenda->root, "Delete event", "Remove this event from the local calendar?",
	    "Delete", delete_answer, agenda) != 0)
		CLEAR(&agenda->delete_uid, free);
}

/* ---- Agenda copy and journal. */
static void copy_agenda(struct agenda *agenda)
{
	char day[11], title[64];
	calendar_key(agenda->day, day);
	calendar_long_date(agenda->day, true, title, sizeof title);
	OWNED char *md = calendar_markdown(cached_events(), day, agenda->account);
	if (md && atom_clipboard_set(agenda->root, md) == 0) {
		OWNED char *text = format("%s agenda copied to clipboard", title);
		notify("Agenda Copied", text);
		set_message(agenda, "Agenda copied as Markdown");
	} else {
		set_message(agenda, "Could not copy the agenda");
	}
	render_agenda(agenda);
}

static void copy_button(atom_widget *widget, void *data)
{
	(void)widget;
	copy_agenda(data);
}

static void quick_note(atom_widget *widget, void *data)
{
	(void)widget;
	open_journal(data, true);
}

static void full_journal(atom_widget *widget, void *data)
{
	(void)widget;
	open_journal(data, false);
}

/* ---- Stock panel keys: [ ] month, { } year, t today, w week start,
 * y copy, n or a add. They are bound outside the forms so typing is safe. */
static void key_previous(atom_widget *w, void *data) { (void)w; step_months(data, -1); }
static void key_next(atom_widget *w, void *data) { (void)w; step_months(data, 1); }
static void key_year_back(atom_widget *w, void *data) { (void)w; step_months(data, -12); }
static void key_year_on(atom_widget *w, void *data) { (void)w; step_months(data, 12); }
static void key_today(atom_widget *w, void *data) { (void)w; step_months(data, 0); }
static void key_week(atom_widget *w, void *data) { (void)w; toggle_week_start(data); }
static void key_copy(atom_widget *w, void *data) { (void)w; copy_agenda(data); }
static void key_add(atom_widget *w, void *data) { (void)w; open_event_form(data); }

static void bind_keys(atom_widget *scope, struct agenda *agenda)
{
	static const struct { unsigned mods; uint32_t key; atom_cb cb; } keys[] = {
		{ 0, ATOM_KEY_LEFTBRACE, key_previous }, { 0, ATOM_KEY_RIGHTBRACE, key_next },
		{ ATOM_MOD_SHIFT, ATOM_KEY_LEFTBRACE, key_year_back },
		{ ATOM_MOD_SHIFT, ATOM_KEY_RIGHTBRACE, key_year_on },
		{ 0, ATOM_KEY_T, key_today }, { ATOM_MOD_SHIFT, ATOM_KEY_T, key_today },
		{ 0, ATOM_KEY_W, key_week }, { ATOM_MOD_SHIFT, ATOM_KEY_W, key_week },
		{ 0, ATOM_KEY_Y, key_copy }, { ATOM_MOD_SHIFT, ATOM_KEY_Y, key_copy },
		{ 0, ATOM_KEY_N, key_add }, { ATOM_MOD_SHIFT, ATOM_KEY_N, key_add },
		{ 0, ATOM_KEY_A, key_add }, { ATOM_MOD_SHIFT, ATOM_KEY_A, key_add },
	};
	for (size_t i = 0; i < TAM_ARRAY_LEN(keys); i++)
		atom_scope_key(scope, keys[i].mods, keys[i].key, keys[i].cb, agenda);
}

static atom_widget *section(atom_widget *col, struct agenda *agenda, bool keys)
{
	atom_widget *box = atom_box_add(col, ATOM_VERTICAL);
	if (!box)
		return NULL;
	atom_box_spacing_set(box, 4);
	atom_box_padding_set(box, 0);
	if (keys)
		bind_keys(box, agenda);
	return box;
}

struct cal_cell {
	int day_num;
	int offset;
	bool in_month;
	bool is_today;
	bool is_selected;
	atom_color dots[4];
	int dot_count;
};

struct cal_grid {
	struct agenda *agenda;
	bool show_weeks;
	int hover_row;
	int hover_col;
	int week_nums[6];
	char headers[7][4];
	struct cal_cell cells[6][7];
	struct atom_rect last_area;
};

static void cal_grid_metrics(const struct cal_grid *g, const atom_widget *canvas,
	struct atom_rect area, int *hdr_h, int *w_area, double *day_w, double *row_h)
{
	*hdr_h = atom_widget_px(canvas, 22);
	if (*hdr_h < 16)
		*hdr_h = 16;
	if (g->show_weeks) {
		*w_area = (int)lround(area.w * 0.13);
		int min_w = atom_widget_px(canvas, 32);
		if (*w_area < min_w)
			*w_area = min_w;
	} else {
		*w_area = 0;
	}
	*day_w = (double)(area.w - *w_area) / 7.0;
	*row_h = (double)(area.h - *hdr_h) / 6.0;
}

static void draw_cal_grid(atom_widget *canvas, struct atom_surface *s,
	struct atom_rect area, void *data)
{
	struct cal_grid *g = data;
	g->last_area = area;
	atom_color bg = atom_widget_color(canvas, "bg");
	atom_color fg = atom_widget_color(canvas, "fg");
	atom_color accent = atom_widget_color(canvas, "accent");
	atom_draw_fill(s, area, bg);

	int hdr_h = 0, w_area = 0;
	double day_w = 0, row_h = 0;
	cal_grid_metrics(g, canvas, area, &hdr_h, &w_area, &day_w, &row_h);
	if (day_w < 8 || row_h < 8)
		return;

	struct atom_font *f_hdr = atom_widget_font(canvas, ATOM_FONT_SANS, 10);
	struct atom_font *f_num = atom_widget_font(canvas, ATOM_FONT_SANS, 12);
	struct atom_font *f_wk = atom_widget_font(canvas, ATOM_FONT_SANS, 10);

	atom_color hdr_col = cal_with_alpha(fg, 130);
	atom_color wk_col = cal_with_alpha(fg, 110);
	atom_color in_month_col = cal_with_alpha(fg, 245);
	atom_color out_month_col = cal_with_alpha(fg, 95);
	atom_color div_col = cal_with_alpha(fg, 48);

	int pad_div = atom_widget_px(canvas, 4);
	int w_col_w = g->show_weeks ? (w_area - pad_div) : 0;

	/* Header row: W and SUN..SAT */
	if (f_hdr) {
		int ty = area.y + (hdr_h - f_hdr->line_h) / 2 + f_hdr->ascent;
		if (g->show_weeks) {
			int tw = atom_text_width(f_hdr, "W", 1);
			int tx = area.x + (w_col_w - tw) / 2;
			atom_text_draw_fit(s, f_hdr, tx, ty, "W", 1, w_col_w, hdr_col);
		}
		for (int c = 0; c < 7; c++) {
			int cx = area.x + w_area + (int)lround(c * day_w);
			int cw = (int)lround((c + 1) * day_w) - (int)lround(c * day_w);
			size_t len = strlen(g->headers[c]);
			int tw = atom_text_width(f_hdr, g->headers[c], len);
			int tx = cx + (cw - tw) / 2;
			atom_text_draw_fit(s, f_hdr, tx, ty, g->headers[c], len, cw, hdr_col);
		}
	}

	/* Vertical divider line between week numbers and days */
	if (g->show_weeks) {
		int line_w = atom_widget_px(canvas, 1);
		if (line_w < 1)
			line_w = 1;
		int div_x = area.x + w_area - pad_div / 2 - line_w / 2;
		int top_pad = atom_widget_px(canvas, 4);
		int bot_pad = atom_widget_px(canvas, 4);
		struct atom_rect div_r = {
			div_x,
			area.y + hdr_h + top_pad,
			line_w,
			area.h - hdr_h - top_pad - bot_pad
		};
		if (div_r.h > 0)
			atom_draw_fill(s, div_r, div_col);
	}

	int inset = atom_widget_px(canvas, 2);
	int rad = atom_widget_px(canvas, 5);
	int bw = atom_widget_px(canvas, 1);
	if (bw < 1)
		bw = 1;
	float dot_r = (float)atom_widget_px(canvas, 2) + 0.5f;
	float dot_step = (float)atom_widget_px(canvas, 7);

	for (int r = 0; r < 6; r++) {
		int ry = area.y + hdr_h + (int)lround(r * row_h);
		int rh = (int)lround((r + 1) * row_h) - (int)lround(r * row_h);

		if (g->show_weeks && f_wk) {
			char wbuf[8];
			snprintf(wbuf, sizeof(wbuf), "%d", g->week_nums[r]);
			size_t wlen = strlen(wbuf);
			int tw = atom_text_width(f_wk, wbuf, wlen);
			int tx = area.x + (w_col_w - tw) / 2;
			int ty = ry + (rh - f_wk->line_h) / 2 + f_wk->ascent - atom_widget_px(canvas, 3);
			atom_text_draw_fit(s, f_wk, tx, ty, wbuf, wlen, w_col_w, wk_col);
		}

		for (int c = 0; c < 7; c++) {
			const struct cal_cell *cell = &g->cells[r][c];
			int cx = area.x + w_area + (int)lround(c * day_w);
			int cw = (int)lround((c + 1) * day_w) - (int)lround(c * day_w);
			struct atom_rect cr = {
				cx + inset,
				ry + inset,
				cw - 2 * inset,
				rh - 2 * inset
			};
			bool hovered = (r == g->hover_row && c == g->hover_col);

			if (cell->is_selected) {
				atom_draw_rrect(s, cr, rad, cal_with_alpha(accent, 48));
				atom_draw_rrect_border(s, cr, rad, bw, cal_with_alpha(accent, 190));
			} else if (cell->is_today) {
				if (hovered)
					atom_draw_rrect(s, cr, rad, cal_with_alpha(fg, 22));
				atom_draw_rrect_border(s, cr, rad, bw, cal_with_alpha(accent, 140));
			} else if (hovered) {
				atom_draw_rrect(s, cr, rad, cal_with_alpha(fg, 22));
			}

			/* Day number */
			if (f_num) {
				char dbuf[8];
				snprintf(dbuf, sizeof(dbuf), "%d", cell->day_num);
				size_t dlen = strlen(dbuf);
				int tw = atom_text_width(f_num, dbuf, dlen);
				int tx = cx + (cw - tw) / 2;
				int num_area_h = rh - atom_widget_px(canvas, 10);
				int ty = ry + (num_area_h - f_num->line_h) / 2 + f_num->ascent + atom_widget_px(canvas, 1);
				atom_color tc = (cell->is_today || cell->is_selected)
					? accent
					: (cell->in_month ? in_month_col : out_month_col);
				atom_text_draw_fit(s, f_num, tx, ty, dbuf, dlen, cw, tc);
			}

			/* Colored event dots under the day number */
			if (cell->dot_count > 0) {
				float total_w = (cell->dot_count - 1) * dot_step;
				float start_x = cx + cw * 0.5f - total_w * 0.5f;
				float dot_y = (float)(ry + rh - atom_widget_px(canvas, 7));
				for (int d = 0; d < cell->dot_count; d++) {
					atom_draw_disc(s, start_x + d * dot_step, dot_y, dot_r, cell->dots[d]);
				}
			}
		}
	}
}

static bool cal_grid_hit(const struct cal_grid *g, const atom_widget *canvas,
	int x, int y, int *out_row, int *out_col)
{
	int hdr_h = 0, w_area = 0;
	double day_w = 0, row_h = 0;
	cal_grid_metrics(g, canvas, g->last_area, &hdr_h, &w_area, &day_w, &row_h);
	if (day_w <= 0 || row_h <= 0 || y < hdr_h || x < w_area)
		return false;
	int r = (int)((y - hdr_h) / row_h);
	int c = (int)((x - w_area) / day_w);
	if (r < 0 || r >= 6 || c < 0 || c >= 7)
		return false;
	*out_row = r;
	*out_col = c;
	return true;
}

static bool input_cal_grid(atom_widget *canvas, const struct atom_canvas_input *in, void *data)
{
	struct cal_grid *g = data;
	struct agenda *agenda = g->agenda;
	if (!agenda)
		return false;

	if (in->type == ATOM_CANVAS_MOTION) {
		int r = -1, c = -1;
		bool hit = cal_grid_hit(g, canvas, in->x, in->y, &r, &c);
		atom_canvas_cursor_set(canvas, hit ? ATOM_CANVAS_CURSOR_POINTER : ATOM_CANVAS_CURSOR_DEFAULT);
		if (r != g->hover_row || c != g->hover_col) {
			g->hover_row = r;
			g->hover_col = c;
			atom_canvas_redraw(canvas);
		}
		return false;
	}
	if (in->type == ATOM_CANVAS_LEAVE) {
		if (g->hover_row != -1 || g->hover_col != -1) {
			g->hover_row = -1;
			g->hover_col = -1;
			atom_canvas_redraw(canvas);
		}
		return false;
	}
	if (in->type == ATOM_CANVAS_PRESS && in->button == ATOM_POINTER_LEFT) {
		int r = -1, c = -1;
		if (cal_grid_hit(g, canvas, in->x, in->y, &r, &c) && agenda->pending == PENDING_NONE) {
			agenda->pending_day_offset = g->cells[r][c].offset;
			agenda->pending = PENDING_DAY;
			atom_loop_defer(atom_main_loop(), run_pending, NULL);
			return true;
		}
		return false;
	}
	if (in->type == ATOM_CANVAS_KEY && agenda->pending == PENDING_NONE) {
		if (in->key == ATOM_KEY_ENTER) {
			agenda->pending = PENDING_TODAY;
			atom_loop_defer(atom_main_loop(), run_pending, NULL);
			return true;
		}
		int delta = 0;
		if (in->key == ATOM_KEY_LEFT)
			delta = -1;
		else if (in->key == ATOM_KEY_RIGHT)
			delta = 1;
		else if (in->key == ATOM_KEY_UP)
			delta = -7;
		else if (in->key == ATOM_KEY_DOWN)
			delta = 7;
		if (delta != 0) {
			int64_t cur_off = 0;
			tam_date_diff_days(agenda->day, agenda->month, &cur_off);
			agenda->pending_day_offset = (int)cur_off + delta;
			agenda->pending = PENDING_DAY;
			atom_loop_defer(atom_main_loop(), run_pending, NULL);
			return true;
		}
	}
	return false;
}

static void free_cal_grid(atom_widget *widget, void *data)
{
	(void)widget;
	free(data);
}

static atom_widget *calendar_grid(atom_widget *parent, struct agenda *agenda, tam_jtree *events)
{
	struct cal_grid *g = zeroed(sizeof *g);
	g->agenda = agenda;
	g->show_weeks = agenda->show_week_numbers;
	g->hover_row = -1;
	g->hover_col = -1;

	for (unsigned i = 0; i < 7; i++) {
		const char *wd = calendar_weekdays[(agenda->week_start + i + 6) % 7];
		for (int k = 0; k < 3 && wd[k]; k++)
			g->headers[i][k] = (char)(wd[k] >= 'a' && wd[k] <= 'z' ? wd[k] - 'a' + 'A' : wd[k]);
		g->headers[i][3] = '\0';
	}

	int weekday = MAX(0, tam_date_weekday(agenda->month));
	int lead = (weekday + 7 - (int)agenda->week_start) % 7;
	char selected[11], today[11];
	calendar_key(agenda->day, selected);
	calendar_key(agenda->today, today);
	size_t n_ev = calendar_count(events);

	for (int row = 0; row < 6; row++) {
		int thursday = (4 + 7 - (int)agenda->week_start) % 7;
		tam_date_t anchor;
		g->week_nums[row] = tam_date_add_days(agenda->month, row * 7 - lead + thursday,
			&anchor) == 0 ? calendar_iso_week(anchor) : 0;

		for (int col = 0; col < 7; col++) {
			int offset = row * 7 + col - lead;
			tam_date_t date;
			if (tam_date_add_days(agenda->month, offset, &date) != 0)
				continue;
			struct cal_cell *cell = &g->cells[row][col];
			cell->day_num = date.day;
			cell->offset = offset;
			cell->in_month = date.month == agenda->month.month &&
				date.year == agenda->month.year;
			char key[11];
			calendar_key(date, key);
			cell->is_today = !strcmp(key, today);
			cell->is_selected = !strcmp(key, selected);

			for (size_t i = 0; i < n_ev && cell->dot_count < 4; i++) {
				tam_jtree *ev = tam_jtree_array_get_idx(events, i);
				if (!calendar_event_on_day(ev, key) || !account_matches(agenda, ev))
					continue;
				const char *cs = calendar_string(ev, "color", "");
				atom_color dc = ATOM_RGB(0x42, 0x85, 0xf4);
				if (*cs)
					atom_color_parse(cs, &dc);
				bool dup = false;
				for (int d = 0; d < cell->dot_count; d++) {
					if (cell->dots[d] == dc) {
						dup = true;
						break;
					}
				}
				if (!dup)
					cell->dots[cell->dot_count++] = dc;
			}
		}
	}

	atom_widget *canvas = atom_canvas_add(parent, draw_cal_grid, g);
	if (!canvas || atom_on(canvas, ATOM_DESTROY, free_cal_grid, g) != 0) {
		atom_del(canvas);
		free(g);
		return NULL;
	}
	atom_expand(canvas, 1, 0);
	atom_min_size(canvas, 340, 254);
	atom_canvas_input_set(canvas, input_cal_grid, g);
	atom_canvas_cursor_set(canvas, ATOM_CANVAS_CURSOR_DEFAULT);
	if (agenda->focus_day)
		atom_focus(canvas);
	return canvas;
}

/* manage-event.lua deletes from local.ics only, so other files keep their events. */
static bool from_local_ics(tam_jtree *event)
{
	const char *path = calendar_string(event, "localPath", "");
	return calendar_same_path(path, local_ics);
}

static void free_text(atom_widget *widget, void *data)
{
	(void)data;
	free(atom_data_get(widget));
}

static void event_row(atom_widget *parent, struct agenda *agenda, tam_jtree *event)
{
	const char *time_text = calendar_string(event, "timeStr",
		tam_jtree_get_boolean(calendar_member(event, "allDay")) ? "All Day" : "");
	const char *summary = calendar_string(event, "summary", "Event");
	const char *account = calendar_string(event, "account", "");
	const char *location = calendar_string(event, "location", "");
	const char *url = calendar_string(event, "meetingUrl", "");
	const char *uid = calendar_string(event, "id", "");
	OWNED char *line = format("%s%s%s%s%s%s%s", time_text, *time_text ? "  " : "",
		*summary ? summary : "Event", *account ? " · " : "", account,
		*location ? "\n" : "", location);
	atom_label_wrap_set(atom_label_add(parent, line), true);
	bool join = calendar_meeting_url_ok(url);
	bool removable = !offline && tam_jtree_get_boolean(calendar_member(event, "isLocal")) &&
		uid_ok(uid) && from_local_ics(event);
	if (!join && !removable)
		return;
	atom_widget *actions = atom_box_add(parent, ATOM_HORIZONTAL);
	atom_box_spacing_set(actions, 4);
	/* Own copies: a cache reload during a form replaces the strings. */
	if (join) {
		atom_widget *open = applet_button(actions, "Join", open_meeting, agenda);
		if (open && atom_on(open, ATOM_DESTROY, free_text, NULL) == 0) {
			atom_data_set(open, strdup(url));
			atom_tooltip_set(open, url);
		} else {
			atom_del(open);
		}
	}
	if (removable) {
		atom_widget *remove = applet_button(actions, "Delete", delete_event, agenda);
		if (remove && atom_on(remove, ATOM_DESTROY, free_text, NULL) == 0) {
			atom_data_set(remove, strdup(uid));
			atom_tooltip_set(remove, "Delete local event");
		} else {
			atom_del(remove);
		}
	}
}

static void toggle_month_picker(atom_widget *button, void *data)
{
	(void)button;
	struct agenda *agenda = data;
	agenda->picker = agenda->picker == PICK_MONTH ? PICK_NONE : PICK_MONTH;
	render_agenda(agenda);
}

static void toggle_year_picker(atom_widget *button, void *data)
{
	(void)button;
	struct agenda *agenda = data;
	if (agenda->picker == PICK_YEAR) {
		agenda->picker = PICK_NONE;
	} else {
		agenda->picker = PICK_YEAR;
		agenda->year_page_start = (int)agenda->month.year - 5;
	}
	render_agenda(agenda);
}

static void pick_month_cb(atom_widget *button, void *data)
{
	struct agenda *agenda = data;
	int m = (int)(intptr_t)atom_data_get(button);
	if (m < 1 || m > 12)
		return;
	agenda->month.month = m;
	agenda->month.day = 1;
	agenda->picker = PICK_NONE;
	render_agenda(agenda);
}

static void pick_year_cb(atom_widget *button, void *data)
{
	struct agenda *agenda = data;
	int y = (int)(intptr_t)atom_data_get(button);
	agenda->month.year = y;
	agenda->month.day = 1;
	agenda->picker = PICK_NONE;
	render_agenda(agenda);
}

static void carousel_years_cb(atom_widget *button, void *data)
{
	struct agenda *agenda = data;
	int delta = (int)(intptr_t)atom_data_get(button);
	agenda->year_page_start += delta;
	render_agenda(agenda);
}

static void toggle_settings(struct agenda *agenda)
{
	if (agenda->editing == EDIT_SETTINGS) {
		end_editing(agenda);
	} else {
		save_form(agenda);
		agenda->editing = EDIT_SETTINGS;
		agenda->picker = PICK_NONE;
		set_message(agenda, NULL);
		render_agenda(agenda);
	}
}

static void go_today(struct agenda *agenda)
{
	agenda->picker = PICK_NONE;
	if (agenda->editing == EDIT_SETTINGS)
		agenda->editing = EDIT_NONE;
	step_months(agenda, 0);
}

enum hdr_kind { HDR_GEAR, HDR_CLOSE, HDR_TITLE };

struct hdr_widget {
	struct agenda *agenda;
	enum hdr_kind kind;
	bool active;
	bool hovered;
	char *text;
};

static void free_hdr_widget(atom_widget *w, void *data)
{
	(void)w;
	struct hdr_widget *h = data;
	free(h->text);
	free(h);
}

static void draw_hdr_widget(atom_widget *canvas, struct atom_surface *s,
	struct atom_rect area, void *data)
{
	struct hdr_widget *h = data;
	atom_color bg = atom_widget_color(canvas, "bg");
	atom_color fg = atom_widget_color(canvas, "fg");
	atom_color accent = atom_widget_color(canvas, "accent");
	atom_draw_fill(s, area, bg);

	int rad = atom_widget_px(canvas, 6);
	if (h->active)
		atom_draw_rrect(s, area, rad, cal_with_alpha(accent, 42));
	else if (h->hovered)
		atom_draw_rrect(s, area, rad, cal_with_alpha(fg, 26));

	if (h->kind == HDR_TITLE) {
		struct atom_font *f = atom_widget_font(canvas, ATOM_FONT_SANS, 13);
		if (f && h->text) {
			size_t len = strlen(h->text);
			int pad = atom_widget_px(canvas, 6);
			int avail = area.w - 2 * pad;
			int tw = atom_text_width(f, h->text, len);
			int tx = area.x + pad + (tw < avail ? (avail - tw) / 2 : 0);
			int ty = area.y + (area.h - f->line_h) / 2 + f->ascent;
			atom_color tc = h->hovered ? accent : cal_with_alpha(fg, 240);
			atom_text_draw_fit(s, f, tx, ty, h->text, len, avail, tc);
		}
		return;
	}

	float cx = area.x + area.w * 0.5f;
	float cy = area.y + area.h * 0.5f;
	float sc = (float)atom_widget_px(canvas, 100) / 100.0f;
	if (sc < 1.0f)
		sc = 1.0f;
	atom_color ic = h->active ? accent : (h->hovered ? fg : cal_with_alpha(fg, 210));

	if (h->kind == HDR_CLOSE) {
		/* Crisp window close X (two clean diagonal strokes) */
		float r = 5.2f * sc;
		float w = 2.0f * sc;
		float d1[4] = { cx - r, cy - r, cx + r, cy + r };
		float d2[4] = { cx + r, cy - r, cx - r, cy + r };
		atom_draw_polyline(s, d1, 2, w, ic);
		atom_draw_polyline(s, d2, 2, w, ic);
		/* Round endcaps so the X looks crisp like a native titlebar button */
		float cap = w * 0.48f;
		atom_draw_disc(s, cx - r, cy - r, cap, ic);
		atom_draw_disc(s, cx + r, cy + r, cap, ic);
		atom_draw_disc(s, cx + r, cy - r, cap, ic);
		atom_draw_disc(s, cx - r, cy + r, cap, ic);
	} else if (h->kind == HDR_GEAR) {
		/* Crisp 8-tooth vector gear with true transparent center hole */
		const float pi = 3.14159265f;
		float r_ring = 4.6f * sc;
		float ring_w = 1.9f * sc;
		float pts[66];
		for (int i = 0; i <= 32; i++) {
			float a = (2.0f * pi * i) / 32.0f;
			pts[i * 2] = cx + cosf(a) * r_ring;
			pts[i * 2 + 1] = cy + sinf(a) * r_ring;
		}
		atom_draw_polyline(s, pts, 33, ring_w, ic);
		float t_in = 5.0f * sc;
		float t_out = 7.4f * sc;
		float t_w = 2.2f * sc;
		for (int i = 0; i < 8; i++) {
			float a = (2.0f * pi * i) / 8.0f;
			float ca = cosf(a), sa = sinf(a);
			float seg[4] = {
				cx + ca * t_in, cy + sa * t_in,
				cx + ca * t_out, cy + sa * t_out
			};
			atom_draw_polyline(s, seg, 2, t_w, ic);
		}
	}
}

static bool input_hdr_widget(atom_widget *canvas, const struct atom_canvas_input *in, void *data)
{
	struct hdr_widget *h = data;
	struct agenda *agenda = h->agenda;
	if (!agenda)
		return false;

	if (in->type == ATOM_CANVAS_MOTION) {
		atom_canvas_cursor_set(canvas, ATOM_CANVAS_CURSOR_POINTER);
		if (!h->hovered) {
			h->hovered = true;
			atom_canvas_redraw(canvas);
		}
		return false;
	}
	if (in->type == ATOM_CANVAS_LEAVE) {
		if (h->hovered) {
			h->hovered = false;
			atom_canvas_redraw(canvas);
		}
		return false;
	}
	if (in->type == ATOM_CANVAS_PRESS && in->button == ATOM_POINTER_LEFT) {
		if (agenda->pending == PENDING_NONE) {
			agenda->pending = h->kind == HDR_GEAR ? PENDING_SETTINGS :
				h->kind == HDR_CLOSE ? PENDING_CLOSE : PENDING_TODAY;
			atom_loop_defer(atom_main_loop(), run_pending, NULL);
		}
		return true;
	}
	return false;
}

static atom_widget *add_hdr_widget(atom_widget *parent, struct agenda *agenda,
	enum hdr_kind kind, const char *text, bool active, const char *tip)
{
	struct hdr_widget *h = zeroed(sizeof *h);
	h->agenda = agenda;
	h->kind = kind;
	h->active = active;
	h->text = text != NULL ? strdup(text) : NULL;
	atom_widget *c = atom_canvas_add(parent, draw_hdr_widget, h);
	if (!c || atom_on(c, ATOM_DESTROY, free_hdr_widget, h) != 0) {
		atom_del(c);
		free(h->text);
		free(h);
		return NULL;
	}
	atom_canvas_input_set(c, input_hdr_widget, h);
	atom_canvas_cursor_set(c, ATOM_CANVAS_CURSOR_POINTER);
	if (kind == HDR_TITLE) {
		atom_expand(c, 1, 0);
		atom_min_size(c, 180, 28);
	} else {
		atom_min_size(c, 28, 28);
	}
	if (tip)
		atom_tooltip_set(c, tip);
	return c;
}

static void save_bool_setting(struct agenda *agenda, const char *key, bool val)
{
	tam_jtree *values = tam_jtree_new_object();
	tam_jtree_object_add(values, key, tam_jtree_new_boolean(val));
	save_values(agenda, values);
}

static void toggle_year_bar(struct agenda *agenda)
{
	agenda->show_year_bar = !agenda->show_year_bar;
	save_bool_setting(agenda, "showYearBar", agenda->show_year_bar);
	render_agenda(agenda);
}

static void toggle_life_bar(struct agenda *agenda)
{
	if (agenda->show_life_bar && agenda->birth_year > 0) {
		agenda->show_life_bar = false;
		save_bool_setting(agenda, "showLifeBar", false);
	} else {
		agenda->show_life_bar = true;
		save_bool_setting(agenda, "showLifeBar", true);
		if (agenda->birth_year <= 0) {
			edit_life(agenda);
			return;
		}
	}
	render_agenda(agenda);
}

static void toggle_week_numbers(struct agenda *agenda)
{
	agenda->show_week_numbers = !agenda->show_week_numbers;
	save_bool_setting(agenda, "showWeekNumbers", agenda->show_week_numbers);
	render_agenda(agenda);
}

struct pill_toggle {
	struct agenda *agenda;
	bool on;
	bool hovered;
	int pending_action;
};

static void free_pill_toggle(atom_widget *w, void *data)
{
	(void)w;
	free(data);
}

static void draw_pill_toggle(atom_widget *canvas, struct atom_surface *s,
	struct atom_rect area, void *data)
{
	struct pill_toggle *t = data;
	atom_color bg = atom_widget_color(canvas, "bg");
	atom_color fg = atom_widget_color(canvas, "fg");
	atom_color accent = atom_widget_color(canvas, "accent");

	struct atom_font *f = atom_widget_font(canvas, ATOM_FONT_SANS, 11);
	int pw = atom_widget_px(canvas, 36);
	int ph = atom_widget_px(canvas, 18);
	int gap = atom_widget_px(canvas, 6);
	int px = area.x + (area.w - pw) / 2;
	int py = area.y + (area.h - ph) / 2;
	int rad = ph / 2;
	int bw = atom_widget_px(canvas, 1);
	if (bw < 1)
		bw = 1;

	/* "On" left of pill, "Off" right of pill */
	if (f) {
		int ty = area.y + (area.h - f->line_h) / 2 + f->ascent;
		int on_w = atom_text_width(f, "On", 2);
		int on_x = px - gap - on_w;
		atom_color on_c = t->on ? accent : cal_with_alpha(fg, 100);
		atom_text_draw_fit(s, f, on_x, ty, "On", 2, on_w + 4, on_c);

		int off_w = atom_text_width(f, "Off", 3);
		int off_x = px + pw + gap;
		atom_color off_c = !t->on ? cal_with_alpha(fg, 220) : cal_with_alpha(fg, 100);
		atom_text_draw_fit(s, f, off_x, ty, "Off", 3, off_w + 4, off_c);
	}

	/* Pill track + border */
	struct atom_rect pill = { px, py, pw, ph };
	atom_color track_fill = t->on
		? accent
		: cal_with_alpha(fg, t->hovered ? 48 : 30);
	atom_color track_border = t->on
		? accent
		: cal_with_alpha(fg, t->hovered ? 120 : 80);
	atom_draw_rrect(s, pill, rad, track_fill);
	atom_draw_rrect_border(s, pill, rad, bw, track_border);

	/* Knob: left when On (On (*  ) Off), right when Off (On (  *) Off) */
	int pad = atom_widget_px(canvas, 3);
	int knob = ph - 2 * pad;
	if (knob < 6)
		knob = 6;
	int kx = t->on ? (px + pad) : (px + pw - pad - knob);
	struct atom_rect kr = { kx, py + pad, knob, knob };
	atom_draw_rrect(s, kr, knob / 2, t->on ? bg : cal_with_alpha(fg, 210));
}

static bool input_pill_toggle(atom_widget *canvas, const struct atom_canvas_input *in, void *data)
{
	struct pill_toggle *t = data;
	struct agenda *agenda = t->agenda;
	if (!agenda)
		return false;

	if (in->type == ATOM_CANVAS_MOTION) {
		atom_canvas_cursor_set(canvas, ATOM_CANVAS_CURSOR_POINTER);
		if (!t->hovered) {
			t->hovered = true;
			atom_canvas_redraw(canvas);
		}
		return false;
	}
	if (in->type == ATOM_CANVAS_LEAVE) {
		if (t->hovered) {
			t->hovered = false;
			atom_canvas_redraw(canvas);
		}
		return false;
	}
	if (in->type == ATOM_CANVAS_PRESS && in->button == ATOM_POINTER_LEFT) {
		if (agenda->pending == PENDING_NONE) {
			agenda->pending = t->pending_action;
			atom_loop_defer(atom_main_loop(), run_pending, NULL);
		}
		return true;
	}
	return false;
}

static atom_widget *add_pill_toggle(atom_widget *parent, struct agenda *agenda,
	bool on, int pending_action)
{
	struct pill_toggle *t = zeroed(sizeof *t);
	t->agenda = agenda;
	t->on = on;
	t->pending_action = pending_action;
	atom_widget *c = atom_canvas_add(parent, draw_pill_toggle, t);
	if (!c || atom_on(c, ATOM_DESTROY, free_pill_toggle, t) != 0) {
		atom_del(c);
		free(t);
		return NULL;
	}
	atom_min_size(c, 96, 24);
	atom_canvas_input_set(c, input_pill_toggle, t);
	atom_canvas_cursor_set(c, ATOM_CANVAS_CURSOR_POINTER);
	return c;
}

static void week_sunday_cb(atom_widget *button, void *data)
{
	(void)button;
	set_week_start(data, 0);
}

static void week_monday_cb(atom_widget *button, void *data)
{
	(void)button;
	set_week_start(data, 1);
}

static void settings_modal(atom_widget *parent, struct agenda *agenda)
{
	atom_widget *box = atom_box_add(parent, ATOM_VERTICAL);
	if (!box)
		return;
	atom_box_spacing_set(box, 8);
	atom_style(box, "card");
	atom_scope_key(box, 0, ATOM_KEY_ESC, cancel_editing, agenda);
	atom_style(atom_label_add(box, "Calendar settings"), "heading");

	atom_widget *r1 = atom_box_add(box, ATOM_HORIZONTAL);
	atom_box_spacing_set(r1, 8);
	atom_widget *l1 = atom_label_add(r1, "Year bar");
	atom_expand(l1, 1, 0);
	add_pill_toggle(r1, agenda, agenda->show_year_bar, PENDING_TOGGLE_YEAR);

	atom_widget *r2 = atom_box_add(box, ATOM_HORIZONTAL);
	atom_box_spacing_set(r2, 8);
	atom_widget *l2 = atom_label_add(r2, "Life bar");
	atom_expand(l2, 1, 0);
	applet_button(r2, "Edit…", edit_life_button, agenda);
	bool life_on = agenda->show_life_bar && agenda->birth_year > 0;
	add_pill_toggle(r2, agenda, life_on, PENDING_TOGGLE_LIFE);

	atom_widget *r3 = atom_box_add(box, ATOM_HORIZONTAL);
	atom_box_spacing_set(r3, 8);
	atom_widget *l3 = atom_label_add(r3, "Week numbers");
	atom_expand(l3, 1, 0);
	add_pill_toggle(r3, agenda, agenda->show_week_numbers, PENDING_TOGGLE_WEEKS);

	atom_widget *r4 = atom_box_add(box, ATOM_HORIZONTAL);
	atom_box_spacing_set(r4, 6);
	atom_widget *l4 = atom_label_add(r4, "Start week on");
	atom_expand(l4, 1, 0);
	atom_widget *sun = applet_button(r4, "Sunday", week_sunday_cb, agenda);
	atom_widget *mon = applet_button(r4, "Monday", week_monday_cb, agenda);
	if (sun && agenda->week_start == 0)
		atom_style(sun, "accent");
	if (mon && agenda->week_start == 1)
		atom_style(mon, "accent");

	atom_widget *done_row = atom_box_add(box, ATOM_HORIZONTAL);
	atom_widget *sp_l = atom_label_add(done_row, "");
	atom_expand(sp_l, 1, 0);
	atom_widget *done = applet_button(done_row, "Done", cancel_editing, agenda);
	if (done) {
		atom_style(done, "accent");
		atom_focus(done);
	}
	atom_widget *sp_r = atom_label_add(done_row, "");
	atom_expand(sp_r, 1, 0);
}

static void render_month_picker(atom_widget *parent, struct agenda *agenda)
{
	static const char *const short_months[12] = {
		"Jan", "Feb", "Mar", "Apr", "May", "Jun",
		"Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
	};
	int cur_m = agenda->month.month;
	atom_widget *grid = atom_table_add(parent, 4, 3);
	if (!grid)
		return;
	atom_table_spacing_set(grid, 4, 4);
	for (size_t c = 0; c < 4; c++)
		atom_table_column_expand_set(grid, c, 1);
	for (int i = 0; i < 12; i++) {
		atom_widget *cell = atom_table_cell_add(grid, (size_t)(i % 4), (size_t)(i / 4), 1, 1);
		atom_widget *b = applet_button(cell, short_months[i], pick_month_cb, agenda);
		if (b) {
			atom_data_set(b, (void *)(intptr_t)(i + 1));
			atom_expand(b, 1, 0);
			if (i + 1 == cur_m)
				atom_style(b, "accent");
		}
	}
}

static void render_year_picker(atom_widget *parent, struct agenda *agenda)
{
	int cur_y = (int)agenda->month.year;
	int start = agenda->year_page_start;
	atom_widget *hdr = atom_box_add(parent, ATOM_HORIZONTAL);
	atom_box_padding_set(hdr, 0);
	atom_box_spacing_set(hdr, 4);
	atom_widget *prev = applet_button(hdr, "‹", carousel_years_cb, agenda);
	if (prev)
		atom_data_set(prev, (void *)(intptr_t)(-12));
	OWNED char *range = format("%d – %d", start, start + 11);
	atom_widget *rl = atom_label_add(hdr, range);
	atom_expand(rl, 1, 0);
	atom_align(rl, ATOM_CENTER, ATOM_CENTER);
	atom_style(rl, "small");
	atom_widget *next = applet_button(hdr, "›", carousel_years_cb, agenda);
	if (next)
		atom_data_set(next, (void *)(intptr_t)(12));

	atom_widget *grid = atom_table_add(parent, 4, 3);
	if (!grid)
		return;
	atom_table_spacing_set(grid, 4, 4);
	for (size_t c = 0; c < 4; c++)
		atom_table_column_expand_set(grid, c, 1);
	for (int i = 0; i < 12; i++) {
		int y = start + i;
		OWNED char *yl = format("%d", y);
		atom_widget *cell = atom_table_cell_add(grid, (size_t)(i % 4), (size_t)(i / 4), 1, 1);
		atom_widget *b = applet_button(cell, yl, pick_year_cb, agenda);
		if (b) {
			atom_data_set(b, (void *)(intptr_t)(y));
			atom_expand(b, 1, 0);
			if (y == cur_y)
				atom_style(b, "accent");
		}
	}
}

static bool render_agenda(struct agenda *agenda)
{
	save_form(agenda);
	atom_del(agenda->content);
	/* The month stays put; only the day below it scrolls. */
	atom_widget *body = atom_box_add(agenda->root, ATOM_VERTICAL);
	agenda->content = body;
	if (!body)
		return false;
	atom_expand(body, 1, 1);
	atom_box_spacing_set(body, 4);
	atom_box_padding_set(body, 0);
	bool editing = agenda->editing != EDIT_NONE;

	atom_widget *fixed = section(body, agenda, false);
	atom_box_padding_set(fixed, 0);
	atom_widget *top = section(fixed, agenda, true);
	atom_widget *hdr = atom_box_add(top, ATOM_HORIZONTAL);
	atom_box_padding_set(hdr, 0);
	atom_box_spacing_set(hdr, 4);
	add_hdr_widget(hdr, agenda, HDR_GEAR, NULL, agenda->editing == EDIT_SETTINGS, "Calendar settings");
	char today_str[64];
	calendar_long_date(agenda->today, true, today_str, sizeof today_str);
	OWNED char *today_banner = format("Today is %s", today_str);
	atom_widget *today_btn = add_hdr_widget(hdr, agenda, HDR_TITLE, today_banner, false, "Return to today (t)");
	add_hdr_widget(hdr, agenda, HDR_CLOSE, NULL, false, "Close");
	atom_separator_add(top);

	if (agenda->editing == EDIT_SETTINGS) {
		progress_row(top, agenda, false, agenda->show_year_bar);
		progress_row(top, agenda, true, agenda->show_life_bar && agenda->birth_year > 0);
	} else {
		if (agenda->show_year_bar)
			progress_row(top, agenda, false, true);
		if (agenda->show_life_bar && agenda->birth_year > 0)
			progress_row(top, agenda, true, true);
	}

	/* Modal editors: sit under the header/bars while the month and day wait. */
	if (agenda->editing == EDIT_SETTINGS) {
		settings_modal(section(fixed, agenda, false), agenda);
		return true;
	}
	if (agenda->editing == EDIT_LIFE) {
		life_editor(section(fixed, agenda, false), agenda);
		return true;
	}

	atom_widget *scroll = atom_scroller_add(body);
	atom_widget *col = scroll ? atom_box_add(scroll, ATOM_VERTICAL) : NULL;
	if (!col)
		return false;
	atom_expand(scroll, 1, 1);
	atom_scroller_policy_set(scroll, ATOM_SCROLL_OFF, ATOM_SCROLL_AUTO);
	atom_scroller_keyboard_set(scroll, true);
	atom_box_spacing_set(col, 4);
	atom_box_padding_set(col, 3);
	atom_widget *mid = section(fixed, agenda, true);

	tam_jtree *events = cached_events();
	atom_widget *grid_canvas = calendar_grid(mid, agenda, events);

	atom_widget *nav = atom_box_add(mid, ATOM_HORIZONTAL);
	atom_box_spacing_set(nav, 4);
	atom_widget *previous = applet_button(nav, "‹", move_month, agenda);
	atom_data_set(previous, (void *)(intptr_t)(-1));
	atom_widget *nav_l = atom_label_add(nav, "");
	atom_expand(nav_l, 1, 0);
	atom_widget *m_btn = applet_button(nav, calendar_month_name(agenda->month.month), toggle_month_picker, agenda);
	if (m_btn) {
		atom_style(m_btn, agenda->picker == PICK_MONTH ? "accent" : "flat");
		atom_tooltip_set(m_btn, "Choose month");
	}
	OWNED char *y_name = format("%d", (int)agenda->month.year);
	atom_widget *y_btn = applet_button(nav, y_name, toggle_year_picker, agenda);
	if (y_btn) {
		atom_style(y_btn, agenda->picker == PICK_YEAR ? "accent" : "flat");
		atom_tooltip_set(y_btn, "Choose year");
	}
	atom_widget *nav_r = atom_label_add(nav, "");
	atom_expand(nav_r, 1, 0);
	atom_widget *next = applet_button(nav, "›", move_month, agenda);
	atom_data_set(next, (void *)(intptr_t)(1));
	if (!agenda->focus_day && !editing)
		atom_focus(agenda->focus_nav < 0 ? previous : agenda->focus_nav > 0 ? next : grid_canvas);
	agenda->focus_day = false;

	if (agenda->picker == PICK_MONTH)
		render_month_picker(mid, agenda);
	else if (agenda->picker == PICK_YEAR)
		render_year_picker(mid, agenda);

	atom_separator_add(mid);
	char date_base[64];
	calendar_long_date(agenda->day, false, date_base, sizeof date_base);
	OWNED char *date = format("%s%s", date_base,
		is_same_day(agenda->day, agenda->today) ? " (Today)" : "");
	atom_style(atom_label_add(mid, date), "heading");
	atom_widget *actions = atom_box_add(mid, ATOM_HORIZONTAL);
	atom_box_spacing_set(actions, 4);
	if (!offline) {
		atom_widget *add = applet_button(actions, "Add event", add_event_button, agenda);
		atom_tooltip_set(add, "Add local event (n)");
		if (agenda->editing == EDIT_EVENT)
			atom_style(add, "accent");
	}
	atom_tooltip_set(applet_button(actions, "Copy", copy_button, agenda),
		"Copy agenda as Markdown (y)");
	if (!offline) {
		atom_tooltip_set(applet_button(actions, "Note", quick_note, agenda),
			"Quick note for this date");
		atom_tooltip_set(applet_button(actions, "Journal", full_journal, agenda),
			"Open journal for this date");
	}
	if (agenda->message)
		atom_style(atom_label_add(mid, agenda->message), "muted");
	else if (manage)
		atom_style(atom_label_add(mid, "Updating the local calendar…"), "muted");
	if (agenda->editing == EDIT_EVENT)
		event_form(section(col, agenda, false), agenda);

	atom_widget *bottom = section(col, agenda, true);
	size_t n_ev = calendar_count(events);
	struct accounts *accounts = zeroed(sizeof *accounts + (n_ev + 1) * sizeof(char *));
	accounts->names[accounts->count++] = strdup("All calendars");
	size_t selected = 0;
	for (size_t i = 0; i < n_ev; i++) {
		const char *account = calendar_string(tam_jtree_array_get_idx(events, i), "account", "");
		if (*account && !has_account(accounts, account)) {
			if (agenda->account && !strcmp(account, agenda->account))
				selected = accounts->count;
			accounts->names[accounts->count++] = strdup(account);
		}
	}
	if (!selected)
		CLEAR(&agenda->account, free);
	if (accounts->count > 1) {
		atom_widget *picker = atom_dropdown_add(bottom,
			(const char *const *)accounts->names, accounts->count);
		if (picker && atom_on(picker, ATOM_DESTROY, free_accounts, accounts) == 0) {
			atom_data_set(picker, accounts);
			atom_on(picker, ATOM_SELECTED, set_account, agenda);
			atom_dropdown_selected_set(picker, selected);
			accounts = NULL;
		}
	}
	if (accounts)
		drop_accounts(accounts);

	char key[11];
	calendar_key(agenda->day, key);
	bool any = false;
	for (size_t i = 0; i < calendar_count(events); i++) {
		tam_jtree *event = tam_jtree_array_get_idx(events, i);
		if (!calendar_event_on_day(event, key) || !account_matches(agenda, event))
			continue;
		event_row(bottom, agenda, event);
		any = true;
	}
	if (!any)
		atom_style(atom_label_add(bottom, "No events scheduled"), "muted");
	return previous && next && today_btn;
}

static void agenda_destroy(atom_widget *widget, void *data)
{
	(void)widget;
	struct agenda *agenda = data;
	if (open_agenda == agenda) {
		open_agenda = NULL;
		/* Nothing is watched or held without a panel. */
		CLEAR(&watcher, tam_watch_free);
		CLEAR(&cache, tam_jtree_put);
	}
	free(agenda->account);
	free(agenda->f_title);
	free(agenda->f_start);
	free(agenda->f_end);
	free(agenda->f_location);
	free(agenda->f_born);
	free(agenda->f_span);
	free(agenda->message);
	free(agenda->delete_uid);
	free(agenda);
}

/* The time zone may have changed since the last opening. musl reads
 * /etc/localtime again only after TZ has changed, so change it and put it
 * back. */
static bool local_today(tam_date_t *date)
{
	if (getenv("TZ") == NULL) {
		setenv("TZ", "UTC0", 1);
		tzset();
		unsetenv("TZ");
	}
	tzset();
	tam_instant_t now;
	tam_datetime_t local;
	if (tam_instant_now(&now) != 0 || tam_instant_to_local(now, &local, NULL) != 0)
		return false;
	*date = (tam_date_t){local.year, local.month, local.day};
	return true;
}

static bool shown_unless_false(const char *name)
{
	tam_jtree *value = calendar_member(clock_entry, name);
	return !tam_jtree_is_type(value, TAM_JTREE_BOOL) || tam_jtree_get_boolean(value);
}

static bool calendar_panel(atom_widget *parent)
{
	atom_widget *page = atom_box_add(parent, ATOM_VERTICAL);
	if (page == NULL)
		return false;
	atom_expand(page, 1, 1);
	atom_box_padding_set(page, 0);
	struct agenda *agenda = zeroed(sizeof *agenda);
	if (!local_today(&agenda->today) ||
	    atom_on(page, ATOM_DESTROY, agenda_destroy, agenda) != 0) {
		free(agenda);
		return false;
	}
	agenda->day = agenda->today;
	agenda->month = first_day(agenda->today);
	agenda->week_start = calendar_week_start(clock_entry);
	agenda->birth_year = calendar_birth_year(
		calendar_member(clock_entry, "birthYear"), current_year(agenda));
	agenda->expectancy = calendar_life_expectancy(
		calendar_member(clock_entry, "lifeExpectancy"));
	agenda->show_year_bar = shown_unless_false("showYearBar");
	agenda->show_life_bar = shown_unless_false("showLifeBar");
	agenda->show_week_numbers = shown_unless_false("showWeekNumbers");
	agenda->root = page;
	open_agenda = agenda;
	/* The dock fetches; this follows the file it writes. */
	if (cache_dir != NULL && tam_fs_mkdir_p(cache_dir, 0700)) {
		OWNED char *events = format("%s/events.json", cache_dir);
		watcher = tam_watch_new(atom_main_loop(), 1);
		if (watcher != NULL && events != NULL)
			(void)tam_watch_add_file(watcher, events, cache_changed, NULL);
	}
	read_cache();
	return render_agenda(agenda);
}

static void calendar_settings(tam_jtree *entry)
{
	tam_jtree_put(clock_entry);
	clock_entry = tam_jtree_get(entry);
}

static void calendar_saved(bool ok)
{
	if (!ok && open_agenda != NULL) {
		set_message(open_agenda, "Could not save the calendar settings.");
		refresh();
	}
}

static void calendar_start(void)
{
	/* The week can start as the locale says. */
	setlocale(LC_TIME, "");
	offline = same_text(getenv("TAMLINUX_CLOCK_OFFLINE"), "1");
	cache_dir = tam_xdg_path(TAM_XDG_CACHE, "clock", NULL, false);
	local_ics = tam_xdg_path(TAM_XDG_CONFIG, "clock", "local.ics", false);
}

static void calendar_stop(void)
{
	finish_job(&manage);
	finish_job(&notice);
	finish_job(&journal);
	CLEAR(&manage_title, free);
	CLEAR(&manage_text, free);
	CLEAR(&cache_dir, free);
	CLEAR(&local_ics, free);
	CLEAR(&clock_entry, tam_jtree_put);
}

const struct applet calendar_applet = {
	.name = "calendar",
	.process = "tam-calendar",
	.id = CLOCK_ID,
	.actions = "",
	.back = "Back to Clock",
    .popup_look = true,
	.width = 400,
	.settings = calendar_settings,
	.saved = calendar_saved,
	.start = calendar_start,
	.stop = calendar_stop,
	.panel = calendar_panel,
};
