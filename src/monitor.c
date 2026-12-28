/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Monitors panel: arranges displays, keeps saved layouts, and sets scale,
 * brightness, power and text size through its helpers. */
#include "applet.h"
#include "forecast-io.h"
#include "monitor.h"
#include "text.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <unistd.h>

#include <atom/loop.h>
#include <atom/ui.h>
#include <tam_proc.h>

#define MONITOR_ID "fred.monitor"
#define MONITOR_GLYPH "\xf3\xb0\x8d\xb9" /* 󰍹 */
#define MONITOR_VERSION "2.0.7"

struct mon_panel_view {
	atom_widget *root;
	atom_widget *content;
	int preview_timer;
	int dpms_timer;
};

static struct mon_display live_mons[MON_MAX];
static size_t live_count;
static struct mon_display staged_mons[MON_MAX];
static size_t staged_count;
static bool has_staged;
static enum mon_align cur_align = ALIGN_BOTTOM;

static struct mon_profile profiles[MON_MAX_PROFILES];
static size_t profile_count;
static size_t selected_profile;
static bool confirm_delete;

static char preview_token[96];
static int preview_seconds;
static char dpms_safety_mon[64];
static int dpms_countdown;
static char status_msg[192];

static int text_size_px = 12;
static struct mon_panel_view *open_panel;

static tam_exec_proc_t *state_job;
static tam_exec_proc_t *profiles_job;
static tam_exec_proc_t *layout_job;
static tam_exec_proc_t *action_job;
static tam_exec_proc_t *textsize_job;

static void render_panel(void);

static void finish_job(tam_exec_proc_t **job) {
    if (*job != NULL) {
        CLEAR(job, tam_exec_finish);
    }
}

/* ---------- where the programs are ---------- */

/* What the session says, else the host commands installed with this program
 * or with the packaged desktop. The caller frees. */
static char *compositor_commands_dir(void) {
    const char *env = getenv("TAMLINUX_COMPOSITOR_COMMANDS");
    if (env != NULL && *env != '\0') {
        return *env == '/' && access(env, X_OK) == 0 ? strdup(env) : NULL;
    }
    char self[PATH_MAX];
    const ssize_t length = readlink("/proc/self/exe", self, sizeof self - 1);
    if (length > 0) {
        self[length] = '\0';
        char *slash = strrchr(self, '/');
        *slash = '\0';
        slash = strrchr(self, '/');
        if (slash != NULL && strcmp(slash, "/bin") == 0) {
            *slash = '\0';
            char *path = format("%s/share/tamlinux/shell/host", self);
            if (path != NULL && access(path, X_OK) == 0) {
                return path;
            }
            free(path);
        }
    }
    static const char *const places[] = {
        "/usr/share/tamlinux/shell/host",
        "/usr/lib/tamlinux/current/share/tamlinux/shell/host"
    };
    for (size_t i = 0; i < TAM_ARRAY_LEN(places); i++) {
        if (access(places[i], X_OK) == 0) {
            return strdup(places[i]);
        }
    }
    return NULL;
}

/* The session exports the compositor it started; run that same binary so
 * `tam-pane msg` matches it. The caller frees. */
static char *compositor_program(void) {
    const char *pane = getenv("TAM_PANE_BIN");
    if (pane != NULL && *pane == '/' && access(pane, X_OK) == 0) {
        return strdup(pane);
    }
    return forecast_helper("tam-pane");
}

/* ---------- staging ---------- */

static void ensure_staged(void)
{
	if (has_staged)
		return;
	memcpy(staged_mons, live_mons, sizeof(live_mons));
	staged_count = live_count;
	has_staged = true;
}

static struct mon_display *active_mons(size_t *out_n)
{
	if (has_staged) {
		*out_n = staged_count;
		return staged_mons;
	}
	*out_n = live_count;
	return live_mons;
}

/* ---------- test mode ---------- */

/* TAMLINUX_MONITOR_OFFLINE=1 starts no program: no monitor probe, no
 * brightness, power, layout or text size change. */
static bool monitor_offline(void) {
    return same_text(getenv("TAMLINUX_MONITOR_OFFLINE"), "1");
}

static void read_state(const char *raw, size_t len) {
    (void)monitor_parse_state(raw, len, live_mons, &live_count);
}

static void read_profiles(const char *raw, size_t len) {
    if (monitor_parse_profiles(raw, len, profiles, &profile_count) &&
        selected_profile >= profile_count) {
        selected_profile = 0;
    }
}

/* TAMLINUX_MONITOR_FIXTURE names a file in fred-monitor-state's format. */
static void load_fixture(void) {
    const char *path = getenv("TAMLINUX_MONITOR_FIXTURE");
    if (path == NULL || *path == '\0') {
        return;
    }
    size_t len = 0;
    OWNED char *raw = tam_fs_read(path, MON_OUTPUT_LIMIT, &len);
    if (raw != NULL) {
        read_state(raw, len);
    }
}

/* ---------- async polls & actions ---------- */

/* Every helper starts here, in an environment that holds only what it needs.
 * args ends with NULL. data is NULL or an allocated label that the callback
 * frees. */
static tam_exec_proc_t *start_job(const char *const args[], int deadline,
	size_t limit, const char *input, tam_exec_done_fn done, char *data)
{
	static const char *const keys[] = {
		"HOME", "LC_ALL", "LANG", "XDG_RUNTIME_DIR", "XDG_CONFIG_HOME",
		"XDG_STATE_HOME", "XDG_CACHE_HOME", "WAYLAND_DISPLAY",
		"TAM_PANE_SOCKET", "TAMLINUX_BIN", "TAMLINUX_PLUGINS_DIR", NULL
	};
	char **env = monitor_offline() ? NULL : tam_env_closed(keys);
	if (env == NULL) {
		free(data);
		return NULL;
	}
	tam_vec_t argv = TAM_VEC_INIT(const char *);
	for (size_t i = 0; env[i] != NULL; i++)
		TAM_VEC_PUSH(&argv, const char *, env[i]);
	OWNED char *host = compositor_commands_dir();
	OWNED char *commands = host != NULL ?
		format("TAMLINUX_COMPOSITOR_COMMANDS=%s", host) : NULL;
	if (commands != NULL)
		TAM_VEC_PUSH(&argv, const char *, commands);
	TAM_VEC_PUSH(&argv, const char *, "TAMLINUX_COMPOSITOR_LIVE_ACTIONS=1");
	for (size_t i = 0; args[i] != NULL; i++)
		TAM_VEC_PUSH(&argv, const char *, args[i]);
	TAM_VEC_PUSH(&argv, const char *, NULL);
	const tam_exec_opts_t opts = {
		.timeout_ms = deadline,
		.max_output = limit,
		.input = input,
		.input_len = input != NULL ? strlen(input) : 0
	};
	tam_exec_proc_t *job = tam_exec_start(atom_main_loop(), argv.data, &opts,
		done, data);
	tam_vec_free(&argv);
	tam_env_free(env);
	if (job == NULL)
		free(data);
	return job;
}

static void state_done(tam_exec_result_t *res, void *data)
{
	(void)data;
	finish_job(&state_job);
	if (res && res->stdout_buf && res->stdout_len > 0)
		read_state(res->stdout_buf, res->stdout_len);
	if (open_panel)
		render_panel();
}

static void poll_state(void)
{
	if (state_job)
		return;
	if (monitor_offline()) {
		load_fixture();
		return;
	}
	OWNED char *helper = tam_plugin_helper(MONITOR_ID, "fred-monitor-state");
	if (!helper)
		return;
	const char *const args[] = { helper, NULL };
	state_job = start_job(args, 8000, MON_OUTPUT_LIMIT, NULL, state_done, NULL);
}

static void profiles_done(tam_exec_result_t *res, void *data)
{
	(void)data;
	finish_job(&profiles_job);
	if (res && res->stdout_buf && res->stdout_len > 0)
		read_profiles(res->stdout_buf, res->stdout_len);
	if (open_panel)
		render_panel();
}

static void poll_profiles(void)
{
	if (profiles_job)
		return;
	OWNED char *helper = tam_plugin_helper(MONITOR_ID, "fred-monitor-layout");
	if (!helper)
		return;
	const char *const args[] = { helper, "profile-list", NULL };
	profiles_job = start_job(args, 4000, 65536, NULL, profiles_done, NULL);
}

static void textsize_done(tam_exec_result_t *res, void *data)
{
	(void)data;
	finish_job(&textsize_job);
	if (res && res->stdout_buf) {
		int px = monitor_text_size(res->stdout_buf);
		if (px > 0)
			text_size_px = px;
	}
	if (open_panel)
		render_panel();
}

static void poll_text_size(void)
{
	if (textsize_job)
		return;
	OWNED char *helper = forecast_helper("tam-display-text-size");
	if (!helper)
		return;
	const char *const args[] = { helper, NULL };
	textsize_job = start_job(args, 3000, 4096, NULL, textsize_done, NULL);
}

static void set_text_size(int px)
{
	if (px < MON_TEXT_MIN) px = MON_TEXT_MIN;
	if (px > MON_TEXT_MAX) px = MON_TEXT_MAX;
	text_size_px = px;
	OWNED char *helper = forecast_helper("tam-display-text-size");
	if (!helper)
		return;
	finish_job(&textsize_job);
	char size[16];
	snprintf(size, sizeof(size), "%d", px);
	const char *const args[] = { helper, size, NULL };
	textsize_job = start_job(args, 4000, 4096, NULL, textsize_done, NULL);
	if (open_panel)
		render_panel();
}

static void action_done(tam_exec_result_t *res, void *data)
{
	OWNED char *label = data;
	finish_job(&action_job);
	if (res && (res->exit_code != 0 || res->error || res->timed_out)) {
		if (res->timed_out) {
			snprintf(status_msg, sizeof(status_msg), "%s timed out.",
				label ? label : "Monitor action");
		} else if (res->stderr_buf && res->stderr_len > 0) {
			OWNED char *line = strndup(res->stderr_buf,
				strcspn(res->stderr_buf, "\n"));
			OWNED char *err = plain(line, sizeof(status_msg) - 1);
			if (err && *err)
				snprintf(status_msg, sizeof(status_msg), "%s", err);
			else
				snprintf(status_msg, sizeof(status_msg), "%s failed.",
					label ? label : "Monitor action");
		} else {
			snprintf(status_msg, sizeof(status_msg), "%s failed.",
				label ? label : "Monitor action");
		}
	} else if (label && strncmp(label, "Link retrain", 12) == 0) {
		snprintf(status_msg, sizeof(status_msg), "%s completed.", label);
	}
	poll_state();
	if (open_panel)
		render_panel();
}

static void set_brightness(const char *mon_name, int pct)
{
	if (pct < 5) pct = 5;
	if (pct > 100) pct = 100;
	for (size_t i = 0; i < live_count; i++)
		if (!strcmp(live_mons[i].name, mon_name))
			live_mons[i].brightness = pct;
	for (size_t i = 0; i < staged_count; i++)
		if (!strcmp(staged_mons[i].name, mon_name))
			staged_mons[i].brightness = pct;
	OWNED char *helper = tam_plugin_helper(MONITOR_ID, "fred-monitor-state");
	if (!helper)
		return;
	finish_job(&action_job);
	char level[16];
	snprintf(level, sizeof(level), "%d", pct);
	const char *const args[] = { helper, "--set-brightness", mon_name, level, NULL };
	action_job = start_job(args, 6000, 4096, NULL, action_done,
		format("Brightness on %s", mon_name));
	if (open_panel)
		render_panel();
}

static void run_dpms(const char *mon_name, bool on)
{
	OWNED char *pane = compositor_program();
	const char *const args[] = { pane ? pane : "tam-pane", "msg", "dispatch",
		"dpms", on ? "on" : "off", mon_name, NULL };
	finish_job(&action_job);
	action_job = start_job(args, 4000, 4096, NULL, action_done,
		format("DPMS %s on %s", on ? "on" : "off", mon_name));
}

static bool dpms_tick(void *unused)
{
	(void)unused;
	if (!open_panel || !dpms_safety_mon[0])
		return false;
	dpms_countdown--;
	if (dpms_countdown <= 0) {
		char mon[64];
		snprintf(mon, sizeof(mon), "%s", dpms_safety_mon);
		dpms_safety_mon[0] = '\0';
		open_panel->dpms_timer = 0;
		run_dpms(mon, true);
		snprintf(status_msg, sizeof(status_msg), "%s", "Restored monitor power automatically.");
		render_panel();
		return false;
	}
	render_panel();
	return true;
}

static void toggle_dpms_cb(atom_widget *btn, void *data)
{
	(void)btn;
	const char *name = data;
	if (!name || !*name)
		return;
	if (!strcmp(dpms_safety_mon, name)) {
		dpms_safety_mon[0] = '\0';
		if (open_panel && open_panel->dpms_timer) {
			atom_loop_timer_cancel(atom_main_loop(), open_panel->dpms_timer);
			open_panel->dpms_timer = 0;
		}
		run_dpms(name, true);
		snprintf(status_msg, sizeof(status_msg), "%s", "Monitor power restored.");
		if (open_panel)
			render_panel();
		return;
	}
	bool cur_on = true;
	for (size_t i = 0; i < live_count; i++)
		if (!strcmp(live_mons[i].name, name))
			cur_on = live_mons[i].dpms;
	if (cur_on) {
		snprintf(dpms_safety_mon, sizeof(dpms_safety_mon), "%s", name);
		dpms_countdown = 10;
		run_dpms(name, false);
		if (open_panel) {
			if (open_panel->dpms_timer)
				atom_loop_timer_cancel(atom_main_loop(), open_panel->dpms_timer);
			open_panel->dpms_timer = atom_loop_timer(atom_main_loop(), 1000, dpms_tick, NULL);
			render_panel();
		}
	} else {
		run_dpms(name, true);
	}
}

static void reset_mon_cb(atom_widget *btn, void *data)
{
	(void)btn;
	const char *name = data;
	OWNED char *helper = tam_plugin_helper(MONITOR_ID, "fred-monitor-reset");
	if (!helper || !name)
		return;
	snprintf(status_msg, sizeof(status_msg), "Retraining link on %s...", name);
	finish_job(&action_job);
	const char *const args[] = { helper, name, NULL };
	action_job = start_job(args, 25000, 8192, NULL, action_done,
		format("Link retrain on %s", name));
	if (open_panel)
		render_panel();
}

/* ---------- layout preview / keep / revert / profiles ---------- */

static bool preview_tick(void *unused)
{
	(void)unused;
	if (!open_panel || !preview_token[0])
		return false;
	preview_seconds--;
	if (preview_seconds <= 0) {
		preview_token[0] = '\0';
		has_staged = false;
		open_panel->preview_timer = 0;
		snprintf(status_msg, sizeof(status_msg), "%s", "Preview timed out; reverted to previous layout.");
		poll_state();
		render_panel();
		return false;
	}
	render_panel();
	return true;
}

static void layout_done(tam_exec_result_t *res, void *data)
{
	OWNED char *op = data;
	finish_job(&layout_job);
	if (res && res->stdout_buf && res->stdout_len > 0) {
		tam_jtree *doc = tam_jtree_parse_strict(res->stdout_buf, res->stdout_len, TAM_JTREE_OBJECT);
		if (doc) {
			bool ok = tam_jtree_get_boolean(tam_jtree_object_get(doc, "ok"));
			if (!ok) {
				const char *err = tam_jtree_str(doc, "error", "Layout action failed");
				snprintf(status_msg, sizeof(status_msg), "%s", err);
				if (!strcmp(op, "keep") && !strstr(err, "recovery state preserved")) {
					preview_token[0] = '\0';
					if (open_panel && open_panel->preview_timer) {
						atom_loop_timer_cancel(atom_main_loop(), open_panel->preview_timer);
						open_panel->preview_timer = 0;
					}
					poll_state();
				}
			} else if (!strcmp(op, "preview")) {
				snprintf(preview_token, sizeof(preview_token), "%s", tam_jtree_str(doc, "token", ""));
				preview_seconds = (int)tam_jtree_num(doc, "seconds", 15);
				snprintf(status_msg, sizeof(status_msg), "%s", "Preview active — confirm within 15 seconds.");
				if (open_panel) {
					if (open_panel->preview_timer)
						atom_loop_timer_cancel(atom_main_loop(), open_panel->preview_timer);
					open_panel->preview_timer = atom_loop_timer(atom_main_loop(), 1000, preview_tick, NULL);
				}
				poll_state();
			} else if (!strcmp(op, "keep")) {
				preview_token[0] = '\0';
				has_staged = false;
				if (open_panel && open_panel->preview_timer) {
					atom_loop_timer_cancel(atom_main_loop(), open_panel->preview_timer);
					open_panel->preview_timer = 0;
				}
				snprintf(status_msg, sizeof(status_msg), "%s", "Layout saved.");
				poll_state();
				poll_profiles();
			} else if (!strcmp(op, "revert")) {
				preview_token[0] = '\0';
				has_staged = false;
				if (open_panel && open_panel->preview_timer) {
					atom_loop_timer_cancel(atom_main_loop(), open_panel->preview_timer);
					open_panel->preview_timer = 0;
				}
				snprintf(status_msg, sizeof(status_msg), "%s", "Layout reverted.");
				poll_state();
			} else if (!strcmp(op, "profile-save")) {
				snprintf(status_msg, sizeof(status_msg), "%s", "Saved layout profile.");
				poll_profiles();
			} else if (!strcmp(op, "profile-delete")) {
				confirm_delete = false;
				snprintf(status_msg, sizeof(status_msg), "%s", "Deleted saved layout.");
				poll_profiles();
			} else if (!strcmp(op, "profile-load")) {
				tam_jtree *lay = tam_jtree_object_get(doc, "layout");
				if (tam_jtree_is_type(lay, TAM_JTREE_ARRAY)) {
					ensure_staged();
					size_t ln = tam_jtree_array_length(lay);
					for (size_t i = 0; i < ln; i++) {
						tam_jtree *s = tam_jtree_array_get_idx(lay, i);
						const char *nm = tam_jtree_str(s, "name", "");
						for (size_t j = 0; j < staged_count; j++) {
							if (strcmp(staged_mons[j].name, nm) != 0)
								continue;
							staged_mons[j].x = (int)tam_jtree_num(s, "x", staged_mons[j].x);
							staged_mons[j].y = (int)tam_jtree_num(s, "y", staged_mons[j].y);
							staged_mons[j].scale = tam_jtree_num(s, "scale", staged_mons[j].scale);
							staged_mons[j].transform = (int)tam_jtree_num(s, "transform", staged_mons[j].transform);
						}
					}
					if (staged_count > 1)
						qsort(staged_mons, staged_count, sizeof(staged_mons[0]), monitor_compare);
					snprintf(status_msg, sizeof(status_msg), "%s", "Saved layout staged. Click Apply to preview.");
				}
			}
			tam_jtree_put(doc);
		}
	}
	if (open_panel)
		render_panel();
}

static void run_layout_cmd(const char *action, const char *arg, const char *stdin_json)
{
	OWNED char *helper = tam_plugin_helper(MONITOR_ID, "fred-monitor-layout");
	if (!helper)
		return;
	finish_job(&layout_job);
	const char *const args[] = { helper, action, arg && *arg ? arg : NULL, NULL };
	layout_job = start_job(args, 8000, 65536, stdin_json, layout_done, strdup(action));
}

static void apply_cb(atom_widget *b, void *d)
{
	(void)b; (void)d;
	size_t n = 0;
	struct mon_display *mons = active_mons(&n);
	OWNED char *json = monitor_layout_json(mons, n);
	run_layout_cmd("preview", NULL, json);
}

static void discard_cb(atom_widget *b, void *d)
{
	(void)b; (void)d;
	has_staged = false;
	status_msg[0] = '\0';
	if (open_panel)
		render_panel();
}

static void keep_cb(atom_widget *b, void *d)
{
	(void)b; (void)d;
	if (preview_token[0])
		run_layout_cmd("keep", preview_token, NULL);
}

static void revert_cb(atom_widget *b, void *d)
{
	(void)b; (void)d;
	if (preview_token[0])
		run_layout_cmd("revert", preview_token, NULL);
}

static void profile_selected_cb(atom_widget *dd, void *d)
{
	(void)d;
	size_t idx = atom_dropdown_selected_get(dd);
	if (idx < profile_count)
		selected_profile = idx;
	confirm_delete = false;
}

static void restore_profile_cb(atom_widget *b, void *d)
{
	(void)b; (void)d;
	if (selected_profile < profile_count)
		run_layout_cmd("profile-load", profiles[selected_profile].id, NULL);
}

static void save_profile_cb(atom_widget *b, void *d)
{
	(void)b; (void)d;
	const char *name = (selected_profile < profile_count)
		? profiles[selected_profile].name : "Default";
	size_t n = 0;
	struct mon_display *mons = active_mons(&n);
	OWNED char *json = monitor_layout_json(mons, n);
	run_layout_cmd("profile-save", name, json);
}

static void delete_profile_cb(atom_widget *b, void *d)
{
	(void)b; (void)d;
	if (selected_profile >= profile_count)
		return;
	if (!confirm_delete) {
		confirm_delete = true;
		snprintf(status_msg, sizeof(status_msg), "%s", "Click Delete again to remove this saved layout.");
		if (open_panel)
			render_panel();
		return;
	}
	run_layout_cmd("profile-delete", profiles[selected_profile].id, NULL);
}

static void align_cb(atom_widget *b, void *d)
{
	(void)b; (void)d;
	cur_align = (enum mon_align)((cur_align + 1) % 3);
	ensure_staged();
	monitor_positions(staged_mons, staged_count, cur_align);
	if (open_panel)
		render_panel();
}

static void identify_cb(atom_widget *b, void *d)
{
	(void)b; (void)d;
	size_t n = 0;
	struct mon_display *mons = active_mons(&n);
	OWNED char *msg = monitor_identify(mons, n);
	snprintf(status_msg, sizeof(status_msg), "%s", msg);
	if (n > 0 && !monitor_offline()) {
		OWNED char *notif = forecast_helper("tam-notification-send");
		if (notif) {
			const char *argv[] = { notif, "Display Identify", msg, NULL };
			(void)tam_spawn_detached(argv);
		}
	}
	if (open_panel)
		render_panel();
}

static void move_left_cb(atom_widget *b, void *data)
{
	(void)b;
	size_t idx = (uintptr_t)data;
	ensure_staged();
	if (idx == 0 || idx >= staged_count)
		return;
	struct mon_display tmp = staged_mons[idx - 1];
	staged_mons[idx - 1] = staged_mons[idx];
	staged_mons[idx] = tmp;
	monitor_positions(staged_mons, staged_count, cur_align);
	if (open_panel)
		render_panel();
}

static void move_right_cb(atom_widget *b, void *data)
{
	(void)b;
	size_t idx = (uintptr_t)data;
	ensure_staged();
	if (idx + 1 >= staged_count)
		return;
	struct mon_display tmp = staged_mons[idx + 1];
	staged_mons[idx + 1] = staged_mons[idx];
	staged_mons[idx] = tmp;
	monitor_positions(staged_mons, staged_count, cur_align);
	if (open_panel)
		render_panel();
}

/* ---------- interactive slider canvas ---------- */

enum slider_kind { SLIDER_SCALE = 0, SLIDER_BRIGHTNESS = 1, SLIDER_TEXT = 2 };

struct slider_ctx {
	enum slider_kind kind;
	size_t mon_index;
	double min_val, max_val, value;
	bool dragging;
};

static void slider_free(atom_widget *w, void *data)
{
	(void)w;
	free(data);
}

static void slider_draw(atom_widget *canvas, struct atom_surface *s,
	struct atom_rect area, void *data)
{
	struct slider_ctx *ctx = data;
	atom_color bg = atom_widget_color(canvas, "bg");
	atom_color fg = atom_widget_color(canvas, "fg");
	atom_color accent = atom_widget_color(canvas, "accent");
	atom_draw_fill(s, area, bg);

	int pad = atom_widget_px(canvas, 8);
	int track_h = atom_widget_px(canvas, 4);
	if (track_h < 3) track_h = 3;
	int knob = atom_widget_px(canvas, 14);
	int x0 = area.x + pad;
	int tw = area.w - 2 * pad;
	if (tw < 10)
		return;
	int cy = area.y + area.h / 2;
	double frac = (ctx->max_val > ctx->min_val)
		? (ctx->value - ctx->min_val) / (ctx->max_val - ctx->min_val) : 0.0;
	if (frac < 0.0) frac = 0.0;
	if (frac > 1.0) frac = 1.0;
	int kx = x0 + (int)lround(frac * tw);

	struct atom_rect track = { x0, cy - track_h / 2, tw, track_h };
	atom_draw_rrect(s, track, track_h / 2, (0x38u << 24) | (fg & 0x00ffffffu));
	if (kx > x0) {
		struct atom_rect fill = { x0, cy - track_h / 2, kx - x0, track_h };
		atom_draw_rrect(s, fill, track_h / 2, accent);
	}
	struct atom_rect kr = { kx - knob / 2, cy - knob / 2, knob, knob };
	atom_draw_rrect(s, kr, knob / 2, accent);
}

static void slider_apply(struct slider_ctx *ctx, double frac, bool commit)
{
	if (frac < 0.0) frac = 0.0;
	if (frac > 1.0) frac = 1.0;
	double v = ctx->min_val + frac * (ctx->max_val - ctx->min_val);
	if (ctx->kind == SLIDER_SCALE) {
		v = round(v * 4.0) / 4.0; /* 0.25x steps */
		ctx->value = v;
		if (commit) {
			ensure_staged();
			if (ctx->mon_index < staged_count) {
				staged_mons[ctx->mon_index].scale = v;
				monitor_positions(staged_mons, staged_count, cur_align);
				if (open_panel)
					render_panel();
			}
		}
	} else if (ctx->kind == SLIDER_BRIGHTNESS) {
		int pct = (int)llround(v / 5.0) * 5;
		if (pct < 5) pct = 5;
		if (pct > 100) pct = 100;
		ctx->value = (double)pct;
		if (commit) {
			size_t n = 0;
			struct mon_display *mons = active_mons(&n);
			if (ctx->mon_index < n)
				set_brightness(mons[ctx->mon_index].name, pct);
		}
	} else if (ctx->kind == SLIDER_TEXT) {
		int px = (int)llround(v);
		ctx->value = (double)px;
		if (commit)
			set_text_size(px);
	}
}

static bool slider_input(atom_widget *canvas, const struct atom_canvas_input *in, void *data)
{
	struct slider_ctx *ctx = data;
	int pad = atom_widget_px(canvas, 8);
	int w = atom_widget_px(canvas, 260);
	/* Use canvas width if wider */
	if (in->x > w)
		w = in->x + pad;
	if (in->type == ATOM_CANVAS_PRESS) {
		ctx->dragging = true;
		double frac = (double)(in->x - pad) / (double)(w > 2 * pad ? w - 2 * pad : 1);
		slider_apply(ctx, frac, true);
		return true;
	}
	if (in->type == ATOM_CANVAS_RELEASE) {
		ctx->dragging = false;
		return true;
	}
	return false;
}

static atom_widget *add_slider(atom_widget *parent, enum slider_kind kind,
	size_t mon_index, double min_v, double max_v, double cur_v, int min_w)
{
	struct slider_ctx *ctx = calloc(1, sizeof *ctx);
	if (!ctx)
		return NULL;
	ctx->kind = kind;
	ctx->mon_index = mon_index;
	ctx->min_val = min_v;
	ctx->max_val = max_v;
	ctx->value = cur_v;
	atom_widget *c = atom_canvas_add(parent, slider_draw, ctx);
	if (!c) {
		free(ctx);
		return NULL;
	}
	atom_min_size(c, min_w, 22);
	atom_expand(c, 1, 0);
	atom_canvas_input_set(c, slider_input, ctx);
	atom_canvas_cursor_set(c, ATOM_CANVAS_CURSOR_POINTER);
	atom_on(c, ATOM_DESTROY, slider_free, ctx);
	return c;
}

/* ---------- panel rendering ---------- */

static const char *align_label(enum mon_align m)
{
	if (m == ALIGN_TOP) return "Align: Top";
	if (m == ALIGN_CENTER) return "Align: Center";
	return "Align: Bottom";
}

static const char *count_title(size_t n)
{
	if (n == 0) return "Display: No Monitors";
	if (n == 1) return "Display: One Monitor";
	if (n == 2) return "Display: Two Monitors";
	if (n == 3) return "Display: Three Monitors";
	return "Display: Monitors";
}

static void render_panel(void)
{
	if (!open_panel)
		return;
	atom_del(open_panel->content);
	open_panel->content = atom_box_add(open_panel->root, ATOM_VERTICAL);
	if (!open_panel->content)
		return;
	atom_expand(open_panel->content, 1, 1);
	atom_box_padding_set(open_panel->content, 4);
	atom_box_spacing_set(open_panel->content, 10);

	size_t n = 0;
	struct mon_display *mons = active_mons(&n);

	/* Header row */
	atom_widget *hdr = atom_box_add(open_panel->content, ATOM_HORIZONTAL);
	atom_box_padding_set(hdr, 0);
	atom_box_spacing_set(hdr, 10);
	OWNED char *tstr = format("%s  %s", MONITOR_GLYPH, count_title(n));
	atom_widget *title = atom_label_add(hdr, tstr);
	atom_style(title, "title");
	atom_widget *id_btn = atom_button_add(hdr, "Identify");
	if (id_btn)
		atom_on(id_btn, ATOM_CLICKED, identify_cb, NULL);
	atom_widget *al_btn = atom_button_add(hdr, align_label(cur_align));
	if (al_btn)
		atom_on(al_btn, ATOM_CLICKED, align_cb, NULL);
	atom_widget *spacer = atom_label_add(hdr, "");
	atom_expand(spacer, 1, 0);
	atom_widget *esc = atom_label_add(hdr, "Esc to close");
	atom_style(esc, "small");

	/* Saved Layouts bar */
	atom_widget *sl_hdr = atom_label_add(open_panel->content, "SAVED LAYOUTS");
	atom_style(sl_hdr, "small");
	atom_widget *sl_row = atom_box_add(open_panel->content, ATOM_HORIZONTAL);
	atom_box_padding_set(sl_row, 0);
	atom_box_spacing_set(sl_row, 8);
	const char *labels[MON_MAX_PROFILES + 1];
	size_t lcount = 0;
	if (profile_count == 0) {
		labels[lcount++] = "No saved layouts yet";
	} else {
		for (size_t i = 0; i < profile_count; i++)
			labels[lcount++] = profiles[i].name;
	}
	atom_widget *dd = atom_dropdown_add(sl_row, labels, lcount);
	if (dd) {
		atom_min_size(dd, 180, 0);
		if (selected_profile < lcount)
			atom_dropdown_selected_set(dd, selected_profile);
		atom_on(dd, ATOM_SELECTED, profile_selected_cb, NULL);
	}
	atom_widget *res_btn = atom_button_add(sl_row, "Restore");
	if (res_btn)
		atom_on(res_btn, ATOM_CLICKED, restore_profile_cb, NULL);
	atom_widget *sav_btn = atom_button_add(sl_row, "Save current");
	if (sav_btn)
		atom_on(sav_btn, ATOM_CLICKED, save_profile_cb, NULL);
	atom_widget *del_btn = atom_button_add(sl_row, confirm_delete ? "Confirm Delete" : "Delete");
	if (del_btn) {
		if (confirm_delete)
			atom_style(del_btn, "danger");
		atom_on(del_btn, ATOM_CLICKED, delete_profile_cb, NULL);
	}

	atom_widget *sl_note = atom_label_add(open_panel->content,
		"Restore only stages a saved arrangement. Apply previews it with the 15-second safety timer.");
	atom_style(sl_note, "small");

	/* Pending preview or staged changes bar */
	if (preview_token[0]) {
		atom_widget *pbar = atom_box_add(open_panel->content, ATOM_HORIZONTAL);
		atom_style(pbar, "card");
		atom_box_spacing_set(pbar, 10);
		OWNED char *pm = format("Keep this layout? Reverting in %ds...", preview_seconds);
		atom_widget *pl = atom_label_add(pbar, pm);
		atom_expand(pl, 1, 0);
		atom_widget *kb = atom_button_add(pbar, "Keep changes");
		if (kb) {
			atom_style(kb, "accent");
			atom_on(kb, ATOM_CLICKED, keep_cb, NULL);
		}
		atom_widget *rb = atom_button_add(pbar, "Revert now");
		if (rb) {
			atom_style(rb, "danger");
			atom_on(rb, ATOM_CLICKED, revert_cb, NULL);
		}
	} else if (has_staged) {
		atom_widget *sbar = atom_box_add(open_panel->content, ATOM_HORIZONTAL);
		atom_style(sbar, "card");
		atom_box_spacing_set(sbar, 10);
		atom_widget *sl = atom_label_add(sbar, "Staged layout changes ready.");
		atom_expand(sl, 1, 0);
		atom_widget *ab = atom_button_add(sbar, "Apply (15s preview)");
		if (ab) {
			atom_style(ab, "accent");
			atom_on(ab, ATOM_CLICKED, apply_cb, NULL);
		}
		atom_widget *db = atom_button_add(sbar, "Discard");
		if (db)
			atom_on(db, ATOM_CLICKED, discard_cb, NULL);
	}

	if (dpms_safety_mon[0]) {
		OWNED char *dm = format("%s powered off — restoring in %ds (click DPMS to restore now).",
			dpms_safety_mon, dpms_countdown);
		atom_widget *dl = atom_label_add(open_panel->content, dm);
		atom_style(dl, "accent");
	}
	if (status_msg[0]) {
		atom_widget *ml = atom_label_add(open_panel->content, status_msg);
		atom_style(ml, "small");
	}

	/* Side-by-side Monitor Cards */
	atom_widget *cards = atom_box_add(open_panel->content, ATOM_HORIZONTAL);
	atom_box_padding_set(cards, 0);
	atom_box_spacing_set(cards, 10);
	for (size_t i = 0; i < n; i++) {
		const struct mon_display *m = &mons[i];
		atom_widget *card = atom_box_add(cards, ATOM_VERTICAL);
		atom_style(card, "card");
		atom_expand(card, 1, 0);
		atom_box_spacing_set(card, 6);
		atom_min_size(card, 320, 0);

		/* Card header */
		atom_widget *ch = atom_box_add(card, ATOM_HORIZONTAL);
		atom_box_padding_set(ch, 0);
		atom_box_spacing_set(ch, 6);
		OWNED char *cn = format("%s %s", MONITOR_GLYPH, m->name);
		atom_widget *nl = atom_label_add(ch, cn);
		atom_style(nl, m->focused ? "heading" : "title");
		atom_widget *dl = atom_label_add(ch, m->description);
		atom_style(dl, "small");
		atom_expand(dl, 1, 0);

		const char *pos = (n == 1) ? "" : (i == 0 ? "Left" : (i + 1 == n ? "Right" : "Center"));
		if (*pos) {
			atom_widget *pl = atom_label_add(ch, pos);
			atom_style(pl, "small");
		}
		if (n > 1) {
			atom_widget *lb = atom_button_add(ch, "\xe2\x86\x90");
			if (lb) {
				atom_on(lb, ATOM_CLICKED, move_left_cb, (void *)(uintptr_t)i);
				if (i == 0)
					atom_disabled_set(lb, true);
			}
			atom_widget *rb = atom_button_add(ch, "\xe2\x86\x92");
			if (rb) {
				atom_on(rb, ATOM_CLICKED, move_right_cb, (void *)(uintptr_t)i);
				if (i + 1 == n)
					atom_disabled_set(rb, true);
			}
		}
		if (m->focused) {
			atom_widget *fb = atom_label_add(ch, "focused");
			atom_style(fb, "badge");
		}
		atom_widget *rst = atom_button_add(ch, "Reset");
		if (rst)
			atom_on(rst, ATOM_CLICKED, reset_mon_cb, (void *)m->name);

		/* Info line */
		OWNED char *info = format("VRR %s \xc2\xb7 workspace %s \xc2\xb7 %dx%d @%.0fHz",
			m->vrr ? "on" : "off", m->workspace, m->width, m->height, m->refresh_rate);
		atom_widget *il = atom_label_add(card, info);
		atom_style(il, "small");

		/* Scale */
		atom_widget *sc_hdr = atom_box_add(card, ATOM_HORIZONTAL);
		atom_box_padding_set(sc_hdr, 0);
		atom_widget *sc_l = atom_label_add(sc_hdr, "SCALE");
		atom_style(sc_l, "small");
		atom_expand(sc_l, 1, 0);
		OWNED char *sc_v = format("%.2g\xc3\x97", m->scale);
		atom_widget *sc_vl = atom_label_add(sc_hdr, sc_v);
		atom_style(sc_vl, "small");
		atom_widget *sc_cap = atom_label_add(card,
			"Sizes everything on this display and changes its usable workspace.");
		atom_style(sc_cap, "small");
		add_slider(card, SLIDER_SCALE, i, 0.75, 2.5, m->scale, 280);

		/* Brightness */
		if (m->brightness_avail) {
			atom_widget *br_hdr = atom_box_add(card, ATOM_HORIZONTAL);
			atom_box_padding_set(br_hdr, 0);
			atom_widget *br_l = atom_label_add(br_hdr, "BRIGHTNESS");
			atom_style(br_l, "small");
			atom_expand(br_l, 1, 0);
			OWNED char *br_v = format("%d%%", m->brightness);
			atom_widget *br_vl = atom_label_add(br_hdr, br_v);
			atom_style(br_vl, "small");
			add_slider(card, SLIDER_BRIGHTNESS, i, 5.0, 100.0, (double)m->brightness, 280);
		}

		/* DPMS */
		atom_widget *dp_row = atom_box_add(card, ATOM_HORIZONTAL);
		atom_box_padding_set(dp_row, 0);
		atom_widget *dp_l = atom_label_add(dp_row, "DPMS");
		atom_style(dp_l, "small");
		atom_expand(dp_l, 1, 0);
		atom_widget *dp_b = atom_button_add(dp_row, m->dpms ? "On" : "Off");
		if (dp_b) {
			atom_style(dp_b, m->dpms ? "accent" : "flat");
			atom_on(dp_b, ATOM_CLICKED, toggle_dpms_cb, (void *)m->name);
		}
	}

	/* Global Settings card */
	atom_widget *gcard = atom_box_add(open_panel->content, ATOM_VERTICAL);
	atom_style(gcard, "card");
	atom_box_spacing_set(gcard, 4);
	atom_widget *gh = atom_box_add(gcard, ATOM_HORIZONTAL);
	atom_box_padding_set(gh, 0);
	atom_widget *gl = atom_label_add(gh, "GLOBAL SETTINGS \xc2\xb7 ALL MONITORS");
	atom_style(gl, "small");
	atom_expand(gl, 1, 0);
	OWNED char *tsv = format("%dpx", text_size_px);
	atom_widget *tsl = atom_label_add(gh, tsv);
	atom_style(tsl, "small");
	atom_widget *gcap = atom_label_add(gcard,
		"Text Size changes fonts in the Tamlinux shell, GTK apps, and terminals everywhere. Per-monitor Scale changes the size of all content on that display and its usable workspace.");
	atom_style(gcap, "small");
	add_slider(gcard, SLIDER_TEXT, 0, MON_TEXT_MIN, MON_TEXT_MAX, (double)text_size_px, 400);

	/* Footer */
	atom_widget *ver = atom_label_add(open_panel->content, "fred.monitor v" MONITOR_VERSION);
	atom_style(ver, "small");
}

static void panel_destroyed(atom_widget *w, void *data)
{
	(void)w;
	struct mon_panel_view *v = data;
	if (v->preview_timer)
		atom_loop_timer_cancel(atom_main_loop(), v->preview_timer);
	if (v->dpms_timer)
		atom_loop_timer_cancel(atom_main_loop(), v->dpms_timer);
	if (open_panel == v)
		open_panel = NULL;
	free(v);
}

/* ---------- the applet ---------- */

static void refresh_all(void) {
    poll_state();
    poll_profiles();
    poll_text_size();
}

static bool monitor_panel(atom_widget *parent)
{
	atom_widget *root = atom_box_add(parent, ATOM_VERTICAL);
	if (!root)
		return false;
	atom_expand(root, 1, 1);
	atom_box_padding_set(root, 0);
	struct mon_panel_view *view = calloc(1, sizeof *view);
	if (!view)
		return false;
	view->root = root;
	if (atom_on(root, ATOM_DESTROY, panel_destroyed, view) != 0) {
		free(view);
		atom_del(root);
		return false;
	}
	open_panel = view;
	confirm_delete = false;
	refresh_all();
	render_panel();
	return true;
}

static void monitor_start(void) {
    applet_item(MONITOR_GLYPH, "", "normal", true);
    refresh_all();
}

static void monitor_stop(void) {
    finish_job(&state_job);
    finish_job(&profiles_job);
    finish_job(&layout_job);
    finish_job(&action_job);
    finish_job(&textsize_job);
    open_panel = NULL;
}

/* The middle button reads everything again; the dock keeps the right one. */
static void monitor_click(bool middle) {
    if (middle) {
        refresh_all();
    }
}

const struct applet monitor_applet = {
    .name = "monitor",
    .process = "tam-monitor",
    .id = MONITOR_ID,
    .actions = "",
    .popup_look = true,
    .start = monitor_start,
    .stop = monitor_stop,
    .panel = monitor_panel,
    .click = monitor_click,
};
