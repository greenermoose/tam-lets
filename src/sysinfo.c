/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fred.sysinfo: processor, sensors, memory, storage and buses, with the power
 * profile. It keeps the settings, cache files and calls it had inside
 * tam-dock.
 *
 * At rest it shows its glyph and does nothing: the computer is read, and the
 * power service followed, only while the panel is open. */
#include "applet.h"
#include "forecast-io.h"
#include "sysinfo.h"
#include "text.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>

#include <atom/loop.h>
#include <tam_power.h>

#define SYSINFO_ID "fred.sysinfo"
#define SYSINFO_GLYPH "\xf3\xb0\x8d\x9b"
#define SYSINFO_VERSION "2.0.5"

enum { PANEL_WIDTH = 680, PANEL_REFRESH_MS = 2500, PHRASE_MS = 3500,
    FIXTURE_BYTES = 65536 };

static const char *const phrases[] = {
	"Crunching numbers", "Herding cores", "Chilling silicon", "Pumping cycles",
	"Dispatching threads", "Wrangling watts", "Polling sensors", "Synthesizing electrons"
};

struct panel_view {
	atom_widget *root;
	atom_widget *content;
	atom_widget *phrase_label;
	int refresh_timer;
	int phrase_timer;
	size_t phrase_index;
};

static bool offline;
static tam_jtree *stats;
static tam_power_t *power;
static struct panel_view *open_panel;

/* A sample in place of the computer, for tests and previews. */
static tam_jtree *fixture(void)
{
	const char *path = getenv("TAMLINUX_SYSINFO_FIXTURE");
	return path && *path == '/' ?
		tam_jtree_read_file(path, FIXTURE_BYTES, TAM_JTREE_OBJECT, NULL) : NULL;
}

static void refresh(void)
{
	tam_jtree *doc = offline ? fixture() : NULL;
	if (offline && !doc && stats)
		return;
	if (!doc)
		doc = sysinfo_probe(tam_power_current(power)->active, false);
	tam_jtree_put(stats);
	stats = doc;
}

static char *format_temp(tam_jtree *object, const char *name)
{
	double value;
	return sysinfo_number(object, name, &value) ?
		format("%.1f\xc2\xb0""C", value) : strdup("--");
}

/* ---------- panel ---------- */

static void free_copy_text(atom_widget *widget, void *data)
{
	(void)widget;
	free(data);
}

static void ensure_styles(void)
{
	static bool loaded;
	if (loaded)
		return;
	loaded = true;
	struct atom_theme theme = *atom_theme_get();
	atom_theme_load_string(&theme,
		"[style]\n"
		"label.sysinfo-heading.font = font-small\n"
		"label.sysinfo-heading.fg = accent\n"
		"button.sysinfo-val.font = font-small\n"
		"button.sysinfo-val.bg = #00000000\n"
		"button.sysinfo-val.border = #00000000\n"
		"button.sysinfo-val.pad-x = 4\n"
		"button.sysinfo-val.pad-y = 1\n"
		"button.sysinfo-urgent.font = font-small\n"
		"button.sysinfo-urgent.fg = danger\n"
		"button.sysinfo-urgent.bg = danger-bg\n"
		"button.sysinfo-urgent.border = #5c3027\n"
		"button.sysinfo-urgent.pad-x = 4\n"
		"button.sysinfo-urgent.pad-y = 1\n"
		"button.sysinfo-profile.font = font-small\n"
		"button.sysinfo-profile.pad-y = 4\n"
		"button.sysinfo-profile-active.font = font-small\n"
		"button.sysinfo-profile-active.bg = accent-bg\n"
		"button.sysinfo-profile-active.fg = accent\n"
		"button.sysinfo-profile-active.border = #5c4f26\n"
		"button.sysinfo-profile-active.pad-y = 4\n"
		"button.sysinfo-action.font = font-small\n"
		"button.sysinfo-action.pad-y = 5\n");
	atom_theme_set(&theme);
}

static bool is_copyable_value(const char *text)
{
	return text && *text && strcmp(text, "--") != 0;
}

static atom_widget *detail_row(atom_widget *parent, const char *label, const char *value, bool urgent)
{
	atom_widget *row = atom_box_add(parent, ATOM_HORIZONTAL);
	if (!row)
		return NULL;
	atom_box_padding_set(row, 0);
	atom_box_spacing_set(row, 6);
	atom_widget *lbl = atom_label_add(row, label);
	atom_expand(lbl, 1, 0);
	atom_style(lbl, "small");
	const char *text = value && *value ? value : "--";
	atom_widget *val = atom_button_add(row, text);
	if (val) {
		atom_style(val, urgent ? "sysinfo-urgent" : "sysinfo-val");
		if (is_copyable_value(text))
			atom_tooltip_set(val, "Click to copy");
		char *copy = strdup(text);
		atom_data_set(val, copy);
		atom_on(val, ATOM_DESTROY, free_copy_text, copy);
	}
	return val;
}

static void copy_clicked(atom_widget *button, void *unused)
{
	(void)unused;
	const char *text = atom_data_get(button);
	if (is_copyable_value(text))
		atom_clipboard_set(button, text);
}

static void bind_copy(atom_widget *button)
{
	if (button)
		atom_on(button, ATOM_CLICKED, copy_clicked, NULL);
}

static void pair(atom_widget *col, const char *label, const char *value, bool urgent)
{
	bind_copy(detail_row(col, label, value, urgent));
}

static void render_panel(void);

static void set_profile(atom_widget *button, void *data)
{
	const char *profile = data;
	if (!offline && !tam_power_set(power, profile))
		atom_tooltip_show(button, "Power profile is unavailable");
}

static void open_btop(atom_widget *button, void *unused)
{
	(void)unused;
	OWNED char *helper = forecast_helper("tam-launch-terminal");
	const char *argv[] = { helper ? helper : "tam-launch-terminal", "btop", NULL };
	if (tam_spawn_detached(argv) != 0) {
		atom_tooltip_show(button, "Could not open btop");
		return;
	}
	applet_panel_close();
}

static char *fmt_num(tam_jtree *obj, const char *key, const char *suffix, int digits)
{
	tam_jtree *v = tam_jtree_object_get(obj, key);
	if (!tam_jtree_is_type(v, TAM_JTREE_DOUBLE) && !tam_jtree_is_type(v, TAM_JTREE_INT))
		return strdup("--");
	if (digits == 0)
		return format("%d%s", (int)llround(tam_jtree_get_double(v)), suffix);
	return format("%.*f%s", digits, tam_jtree_get_double(v), suffix);
}

static void render_panel(void)
{
	if (!open_panel || !open_panel->root || !stats)
		return;
	ensure_styles();
	atom_del(open_panel->content);
	open_panel->content = atom_box_add(open_panel->root, ATOM_VERTICAL);
	if (!open_panel->content)
		return;
	atom_expand(open_panel->content, 1, 1);
	atom_box_padding_set(open_panel->content, 0);
	atom_box_spacing_set(open_panel->content, 6);

	tam_jtree *system = tam_jtree_object_get(stats, "system");
	tam_jtree *cpu = tam_jtree_object_get(stats, "cpu");
	tam_jtree *temps = tam_jtree_object_get(stats, "temperatures");
	tam_jtree *gpu = tam_jtree_object_get(stats, "gpu");
	tam_jtree *memory = tam_jtree_object_get(stats, "memory");
	tam_jtree *storage = tam_jtree_object_get(stats, "storage");
	tam_jtree *network = tam_jtree_object_get(stats, "network");
	tam_jtree *io = tam_jtree_object_get(stats, "io");

	atom_widget *hero = applet_panel_header(open_panel->content);
	if (!hero)
		return;
	atom_box_spacing_set(hero, 12);
	atom_widget *icon = atom_label_add(hero, SYSINFO_GLYPH);
	atom_style(icon, "title");
	atom_widget *hero_text = atom_box_add(hero, ATOM_VERTICAL);
	atom_expand(hero_text, 1, 0);
	atom_box_padding_set(hero_text, 0);
	atom_box_spacing_set(hero_text, 2);
	const char *vendor = tam_jtree_str(system, "vendor", "");
	const char *product = tam_jtree_str(system, "product", "");
	OWNED char *title = (*product)
		? format("%s%s%s", vendor, *vendor ? " " : "", product)
		: strdup("System Hardware");
	atom_widget *title_l = atom_label_add(hero_text, title);
	atom_style(title_l, "title");
	OWNED char *phrase = strdup(phrases[open_panel->phrase_index % TAM_ARRAY_LEN(phrases)]);
	for (char *p = phrase; *p; p++)
		*p = (char)toupper((unsigned char)*p);
	open_panel->phrase_label = atom_label_add(hero_text, phrase);
	atom_style(open_panel->phrase_label, "small");
	OWNED char *badge = NULL;
	tam_jtree *temp_c = tam_jtree_object_get(cpu, "temp_c");
	tam_jtree *avg_mhz = tam_jtree_object_get(cpu, "avg_freq_mhz");
	if (tam_jtree_is_type(temp_c, TAM_JTREE_DOUBLE) || tam_jtree_is_type(temp_c, TAM_JTREE_INT)) {
		OWNED char *ghz = (tam_jtree_is_type(avg_mhz, TAM_JTREE_DOUBLE) ||
			tam_jtree_is_type(avg_mhz, TAM_JTREE_INT))
			? format("%.1f GHz", tam_jtree_get_double(avg_mhz) / 1000.0)
			: strdup(tam_jtree_str(cpu, "topology", "--"));
		badge = format("%.1f\xc2\xb0""C \xc2\xb7 %s", tam_jtree_get_double(temp_c), ghz);
	} else {
		badge = strdup(tam_jtree_str(cpu, "topology", "--"));
	}
	atom_widget *badge_l = atom_label_add(hero, badge);
	atom_style(badge_l, "small");

	atom_separator_add(open_panel->content);

	atom_widget *scroller = atom_scroller_add(open_panel->content);
	if (!scroller)
		return;
	atom_expand(scroller, 1, 1);
	atom_scroller_keyboard_set(scroller, true);
	atom_widget *col = atom_box_add(scroller, ATOM_VERTICAL);
	if (!col)
		return;
	atom_box_padding_set(col, 4);
	atom_box_spacing_set(col, 6);
	atom_widget *cpu_hdr = atom_label_add(col, "PROCESSOR (CPU)");
	atom_style(cpu_hdr, "sysinfo-heading");
	atom_widget *cpu_row = atom_box_add(col, ATOM_HORIZONTAL);
	atom_box_padding_set(cpu_row, 0);
	atom_box_spacing_set(cpu_row, 16);
	atom_widget *cpu_l = atom_box_add(cpu_row, ATOM_VERTICAL);
	atom_expand(cpu_l, 1, 0);
	atom_box_padding_set(cpu_l, 0);
	atom_box_spacing_set(cpu_l, 2);
	atom_widget *cpu_r = atom_box_add(cpu_row, ATOM_VERTICAL);
	atom_expand(cpu_r, 1, 0);
	atom_box_padding_set(cpu_r, 0);
	atom_box_spacing_set(cpu_r, 2);
	pair(cpu_l, "Model", tam_jtree_str(cpu, "model", "--"), false);
	pair(cpu_l, "Topology", tam_jtree_str(cpu, "topology", "--"), false);
	OWNED char *freq = (tam_jtree_is_type(avg_mhz, TAM_JTREE_DOUBLE) ||
		tam_jtree_is_type(avg_mhz, TAM_JTREE_INT))
		? format("%.2f GHz", tam_jtree_get_double(avg_mhz) / 1000.0) : strdup("--");
	pair(cpu_l, "Frequency", freq, false);
	tam_jtree *min_lim = tam_jtree_object_get(cpu, "min_limit_mhz");
	tam_jtree *max_lim = tam_jtree_object_get(cpu, "max_limit_mhz");
	bool has_limits = (tam_jtree_is_type(min_lim, TAM_JTREE_INT) ||
		tam_jtree_is_type(min_lim, TAM_JTREE_DOUBLE)) &&
		(tam_jtree_is_type(max_lim, TAM_JTREE_INT) ||
		tam_jtree_is_type(max_lim, TAM_JTREE_DOUBLE));
	OWNED char *lim = has_limits
		? format("%.2f – %.2f GHz",
			tam_jtree_get_double(min_lim) / 1000.0,
			tam_jtree_get_double(max_lim) / 1000.0)
		: strdup("--");
	pair(cpu_l, "Freq Limits", lim, false);
	tam_jtree *usage = tam_jtree_object_get(cpu, "usage_percent");
	bool has_usage = tam_jtree_is_type(usage, TAM_JTREE_DOUBLE) ||
		tam_jtree_is_type(usage, TAM_JTREE_INT);
	bool usage_urgent = has_usage && tam_jtree_get_double(usage) > 85.0;
	OWNED char *usage_s = has_usage
		? format("%.1f%%", tam_jtree_get_double(usage)) : strdup("--");
	pair(cpu_r, "CPU Usage", usage_s, usage_urgent);
	pair(cpu_r, "Load Avg", tam_jtree_str(cpu, "load_avg", "--"), false);
	pair(cpu_r, "Governor", tam_jtree_str(cpu, "governor", "--"), false);
	pair(cpu_r, "Cache", tam_jtree_str(cpu, "cache", "--"), false);

	atom_widget *profiles = atom_box_add(col, ATOM_HORIZONTAL);
	atom_box_padding_set(profiles, 0);
	atom_box_spacing_set(profiles, 6);
	const char *active = tam_jtree_str(cpu, "power_profile", "balanced");
	struct { const char *id; const char *label; } opts[] = {
		{"power-saver", "Saver"}, {"balanced", "Balanced"}, {"performance", "Performance"}
	};
	for (size_t i = 0; i < TAM_ARRAY_LEN(opts); i++) {
		atom_widget *btn = applet_button(profiles, opts[i].label, set_profile, (void *)opts[i].id);
		if (btn) {
			atom_expand(btn, 1, 0);
			atom_style(btn, !strcmp(active, opts[i].id) ? "sysinfo-profile-active" : "sysinfo-profile");
		}
	}

	atom_separator_add(col);
	atom_widget *th = atom_label_add(col, "THERMAL SENSORS & POWER");
	atom_style(th, "sysinfo-heading");
	atom_widget *trow = atom_box_add(col, ATOM_HORIZONTAL);
	atom_box_padding_set(trow, 0);
	atom_box_spacing_set(trow, 16);
	atom_widget *tl = atom_box_add(trow, ATOM_VERTICAL);
	atom_expand(tl, 1, 0);
	atom_box_padding_set(tl, 0);
	atom_box_spacing_set(tl, 2);
	atom_widget *tr = atom_box_add(trow, ATOM_VERTICAL);
	atom_expand(tr, 1, 0);
	atom_box_padding_set(tr, 0);
	atom_box_spacing_set(tr, 2);
	OWNED char *cpu_temp_s = format_temp(temps, "cpu");
	tam_jtree *cpu_t = tam_jtree_object_get(temps, "cpu");
	bool temp_urgent = (tam_jtree_is_type(cpu_t, TAM_JTREE_DOUBLE) ||
		tam_jtree_is_type(cpu_t, TAM_JTREE_INT)) &&
		tam_jtree_get_double(cpu_t) > 80.0;
	pair(tl, "CPU Temp", cpu_temp_s, temp_urgent);
	OWNED char *nvme_s = format_temp(temps, "nvme");
	pair(tl, "NVMe Drive", nvme_s, false);
	OWNED char *lan1_s = format_temp(temps, "lan1");
	pair(tl, "LAN 1", lan1_s, false);
	OWNED char *pwr_s = fmt_num(gpu, "power_w", " W", 1);
	pair(tl, "GPU Power", pwr_s, false);
	OWNED char *gpu_temp_s = format_temp(temps, "gpu");
	pair(tr, "GPU Temp", gpu_temp_s, false);
	OWNED char *wifi_s = format_temp(temps, "wifi");
	pair(tr, "Wi-Fi", wifi_s, false);
	OWNED char *lan2_s = format_temp(temps, "lan2");
	pair(tr, "LAN 2", lan2_s, false);
	tam_jtree *clk = tam_jtree_object_get(gpu, "clock_mhz");
	tam_jtree *volt = tam_jtree_object_get(gpu, "voltage_v");
	OWNED char *clk_s = NULL;
	if (tam_jtree_is_type(clk, TAM_JTREE_INT) || tam_jtree_is_type(clk, TAM_JTREE_DOUBLE)) {
		if (tam_jtree_is_type(volt, TAM_JTREE_DOUBLE) || tam_jtree_is_type(volt, TAM_JTREE_INT))
			clk_s = format("%d MHz (%.2fV)", (int)tam_jtree_get_double(clk),
				tam_jtree_get_double(volt));
		else
			clk_s = format("%d MHz", (int)tam_jtree_get_double(clk));
	} else {
		clk_s = strdup("--");
	}
	pair(tr, "GPU Clock", clk_s, false);

	atom_separator_add(col);
	atom_widget *mh = atom_label_add(col, "MOTHERBOARD & FIRMWARE");
	atom_style(mh, "sysinfo-heading");
	atom_widget *mrow = atom_box_add(col, ATOM_HORIZONTAL);
	atom_box_padding_set(mrow, 0);
	atom_box_spacing_set(mrow, 16);
	atom_widget *ml = atom_box_add(mrow, ATOM_VERTICAL);
	atom_expand(ml, 1, 0);
	atom_box_padding_set(ml, 0);
	atom_box_spacing_set(ml, 2);
	atom_widget *mr = atom_box_add(mrow, ATOM_VERTICAL);
	atom_expand(mr, 1, 0);
	atom_box_padding_set(mr, 0);
	atom_box_spacing_set(mr, 2);
	pair(ml, "Motherboard", tam_jtree_str(system, "board", "--"), false);
	pair(ml, "Chassis", tam_jtree_str(system, "chassis", "--"), false);
	pair(ml, "Kernel", tam_jtree_str(system, "kernel", "--"), false);
	const char *bios_ver = tam_jtree_str(system, "bios_version", "--");
	const char *bios_date = tam_jtree_str(system, "bios_date", "");
	OWNED char *bios = (*bios_date && strcmp(bios_date, "--") != 0)
		? format("%s (%s)", bios_ver, bios_date)
		: strdup(bios_ver);
	pair(mr, "BIOS", bios, false);
	pair(mr, "EC Firmware", tam_jtree_str(system, "ec_version", "--"), false);
	pair(mr, "System Uptime", tam_jtree_str(system, "uptime", "--"), false);

	atom_separator_add(col);
	atom_widget *sh = atom_label_add(col, "MEMORY & STORAGE");
	atom_style(sh, "sysinfo-heading");
	atom_widget *srow = atom_box_add(col, ATOM_HORIZONTAL);
	atom_box_padding_set(srow, 0);
	atom_box_spacing_set(srow, 16);
	atom_widget *sl = atom_box_add(srow, ATOM_VERTICAL);
	atom_expand(sl, 1, 0);
	atom_box_padding_set(sl, 0);
	atom_box_spacing_set(sl, 2);
	atom_widget *sr = atom_box_add(srow, ATOM_VERTICAL);
	atom_expand(sr, 1, 0);
	atom_box_padding_set(sr, 0);
	atom_box_spacing_set(sr, 2);
	OWNED char *ram_use = format("%.1f / %.1f GB (%d%%)",
		tam_jtree_num(memory, "used_gb", 0), tam_jtree_num(memory, "total_gb", 0),
		(int)llround(tam_jtree_num(memory, "used_percent", 0)));
	pair(sl, "RAM In-Use", ram_use, false);
	OWNED char *ram_av = format("%.1f GB", tam_jtree_num(memory, "avail_gb", 0));
	pair(sl, "RAM Avail", ram_av, false);
	pair(sl, "Drive Model", tam_jtree_str(storage, "model", "--"), false);
	OWNED char *swap = format("%.1f / %.1f GB",
		tam_jtree_num(memory, "swap_used_gb", 0), tam_jtree_num(memory, "swap_total_gb", 0));
	pair(sr, "ZRAM / Swap", swap, false);
	OWNED char *root = format("%.1f / %.1f GB (%d%%)",
		tam_jtree_num(storage, "used_gb", 0), tam_jtree_num(storage, "total_gb", 0),
		(int)llround(tam_jtree_num(storage, "used_percent", 0)));
	pair(sr, "Root (/)", root, false);
	OWNED char *free_d = format("%.1f GB free", tam_jtree_num(storage, "free_gb", 0));
	pair(sr, "Free Disk", free_d, false);

	atom_separator_add(col);
	atom_widget *ih = atom_label_add(col, "I/O & BUS CONTROLLERS");
	atom_style(ih, "sysinfo-heading");
	atom_widget *irow = atom_box_add(col, ATOM_HORIZONTAL);
	atom_box_padding_set(irow, 0);
	atom_box_spacing_set(irow, 16);
	atom_widget *il = atom_box_add(irow, ATOM_VERTICAL);
	atom_expand(il, 1, 0);
	atom_box_padding_set(il, 0);
	atom_box_spacing_set(il, 2);
	atom_widget *ir = atom_box_add(irow, ATOM_VERTICAL);
	atom_expand(ir, 1, 0);
	atom_box_padding_set(ir, 0);
	atom_box_spacing_set(ir, 2);
	pair(il, "Ethernet", tam_jtree_str(io, "ethernet", "--"), false);
	pair(il, "Wireless", tam_jtree_str(io, "wifi", "--"), false);
	OWNED char *net_s = NULL;
	if (tam_jtree_get_boolean(tam_jtree_object_get(network, "available"))) {
		OWNED char *rx = fmt_num(network, "rx_kbps", "", 1);
		OWNED char *tx = fmt_num(network, "tx_kbps", "", 1);
		net_s = format("%s \xe2\x86\x93%s \xe2\x86\x91%s KB/s",
			tam_jtree_str(network, "iface", "?"), rx, tx);
	} else {
		net_s = strdup("unavailable");
	}
	pair(il, "Net rate", net_s, false);
	pair(ir, "Graphics", tam_jtree_str(io, "graphics", "--"), false);
	pair(ir, "HD Audio", tam_jtree_str(io, "audio", "--"), false);
	tam_jtree *usb = tam_jtree_object_get(io, "usb_peripherals");
	if (tam_jtree_is_type(usb, TAM_JTREE_ARRAY) && tam_jtree_array_length(usb) > 0) {
		char joined[1024] = "";
		for (size_t i = 0; i < tam_jtree_array_length(usb); i++) {
			const size_t used = strlen(joined);
			snprintf(joined + used, sizeof joined - used, "%s%s", used ? ", " : "",
				tam_jtree_get_string(tam_jtree_array_get_idx(usb, i)));
		}
		pair(col, "Connected USB", joined, false);
	}

	atom_separator_add(col);
	atom_widget *btop = applet_button(col, "Open System Monitor (btop)", open_btop, NULL);
	if (btop) {
		atom_expand(btop, 1, 0);
		atom_style(btop, "sysinfo-action");
	}
	atom_widget *ver = atom_label_add(col, "fred.sysinfo v" SYSINFO_VERSION);
	atom_style(ver, "small");
}

static bool panel_refresh_tick(void *unused)
{
	(void)unused;
	refresh();
	render_panel();
	return true;
}

static bool phrase_tick(void *unused)
{
	(void)unused;
	if (!open_panel)
		return false;
	open_panel->phrase_index++;
	if (open_panel->phrase_label) {
		OWNED char *phrase = strdup(phrases[open_panel->phrase_index % TAM_ARRAY_LEN(phrases)]);
		for (char *p = phrase; *p; p++)
			*p = (char)toupper((unsigned char)*p);
		atom_label_text_set(open_panel->phrase_label, phrase);
	}
	return true;
}

static void profiles_changed(void *unused)
{
	(void)unused;
	refresh();
	render_panel();
}

static void panel_destroyed(atom_widget *widget, void *data)
{
	(void)widget;
	struct panel_view *view = data;
	tam_loop_timer_cancel(atom_main_loop(), view->refresh_timer);
	tam_loop_timer_cancel(atom_main_loop(), view->phrase_timer);
	if (open_panel == view) {
		open_panel = NULL;
		CLEAR(&power, tam_power_close);
	}
	free(view);
}

static bool build(atom_widget *parent)
{
	atom_widget *root = atom_box_add(parent, ATOM_VERTICAL);
	struct panel_view *view = root ? calloc(1, sizeof *view) : NULL;
	if (!view || atom_on(root, ATOM_DESTROY, panel_destroyed, view) != 0) {
		free(view);
		atom_del(root);
		return false;
	}
	view->root = root;
	atom_expand(root, 1, 1);
	atom_box_padding_set(root, 0);
	open_panel = view;
	if (!offline)
		power = tam_power_open(atom_main_loop(), profiles_changed, NULL);
	refresh();
	render_panel();
	view->refresh_timer = atom_loop_timer(atom_main_loop(), PANEL_REFRESH_MS, panel_refresh_tick, NULL);
	view->phrase_timer = atom_loop_timer(atom_main_loop(), PHRASE_MS, phrase_tick, NULL);
	return true;
}

/* ---------- the applet ---------- */

static void start(void)
{
	offline = same_text(getenv("TAMLINUX_SYSINFO_OFFLINE"), "1");
	applet_item(SYSINFO_GLYPH, "", "normal", true);
}

static void stop(void)
{
	CLEAR(&stats, tam_jtree_put);
}

static void action(const char *name)
{
	(void)name; /* refresh is the only one */
	if (open_panel) {
		refresh();
		render_panel();
	}
}

const struct applet sysinfo_applet = {
	.name = "sysinfo",
	.process = "tam-sysinfo",
	.id = SYSINFO_ID,
	.actions = "refresh",
	.width = PANEL_WIDTH,
	.start = start,
	.stop = stop,
	.panel = build,
	.action = action,
};
