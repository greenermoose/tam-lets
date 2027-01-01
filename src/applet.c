/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "applet.h"
#include "text.h"

#include <stdio.h>
#include <sys/prctl.h>

#include <tam.h>

enum { VERSION_SPOKEN = 1, OUTPUTS = 24 };

static const struct applet *self;
static tam_link_t *dock;
static bool started;
static struct {
    atom_widget *window;
    long serial;   /* the dock's number for this opening */
    bool hover;    /* closes when the pointer leaves, until it is used */
    bool has_back; /* opened from Settings; show "Back to System" in header */
} panel;

static void send_panel(long serial, const char *state) {
    char number[24];
    snprintf(number, sizeof number, "%ld", serial);
    tam_link_send(dock, "panel", "serial", number, "state", state, NULL);
}

static void close_panel(void) {
    atom_widget *window = panel.window;
    panel.window = NULL;
    atom_del(window);
}

/* The panel closed from this side. */
static void panel_ended(const char *state) {
    if (panel.window != NULL) {
        close_panel();
        send_panel(panel.serial, state);
    }
}

void applet_changed(void) {
    if (dock != NULL) {
        tam_link_send(dock, "changed", NULL);
    }
}

void applet_panel_close(void) {
    panel_ended("closed");
}

static void close_clicked(atom_widget *button, void *data) {
    (void)button;
    (void)data;
    applet_panel_close();
}

static void back(atom_widget *button, void *data);

atom_widget *applet_panel_header(atom_widget *parent) {
    atom_widget *slot = atom_panel_header_add(parent, close_clicked, NULL);
    if (slot != NULL && panel.has_back) {
        atom_on(atom_button_add(slot, "Back to System"), ATOM_CLICKED, back, NULL);
    }
    return slot;
}

atom_widget *applet_button(atom_widget *parent, const char *text, atom_cb cb,
    void *data) {
    atom_widget *button = atom_button_add(parent, text);
    if (button != NULL && atom_on(button, ATOM_CLICKED, cb, data) == 0) {
        return button;
    }
    atom_del(button);
    return NULL;
}

static void panel_lost(atom_widget *window, void *data) {
    (void)data;
    if (window == panel.window) {
        panel_ended("closed");
    }
}

static void escape(atom_widget *window, void *data) {
    (void)window;
    (void)data;
    panel_ended("closed");
}

static void back(atom_widget *button, void *data) {
    (void)button;
    (void)data;
    panel_ended("back");
}

static void used(void) {
    if (panel.hover) {
        panel.hover = false;
        send_panel(panel.serial, "pinned");
    }
}

static void panel_clicked(atom_widget *hit, int x, int y, void *data) {
    (void)hit;
    (void)x;
    (void)y;
    (void)data;
    used();
}

static bool panel_key(atom_widget *window, uint32_t code, unsigned mods,
    const char *keysym, bool pressed, void *data) {
    (void)window;
    (void)mods;
    (void)keysym;
    (void)data;
    if (pressed && code != ATOM_KEY_ESC) {
        used();
    }
    return false;
}

static void panel_hover(atom_widget *window, bool inside, void *data) {
    (void)data;
    if (window == panel.window) {
        send_panel(panel.serial, inside ? "entered" : "left");
    }
}

static void show_guide(void *data) {
    (void)data;
    static const tam_tui_action_t rows[] = {
        {"focus", "Next or previous control", {"Tab", "Shift+Tab"}, 0},
        {"use", "Use the control", {"Enter", "Space"}, 0},
        {"look", "Curve and Hours: look earlier or later", {"Left", "Right"}, 0},
        {"now", "Tide curve: back to now", {"Home"}, 0},
        {"close", "Close the panel", {"Escape"}, 0},
    };
    atom_guide_open(panel.window, &(tam_guide_t){
        .program = "tam-lets", .version = LETS_VERSION,
        .context = self->name,
        .intro = "This panel opened from the dock. Escape closes it.",
        .extra = rows, .count = sizeof rows / sizeof rows[0] });
}

static bool build_panel(const tam_link_msg_t *msg) {
    const char *output = tam_link_get(msg, "output");
    const char *edge = tam_link_get(msg, "edge");
    struct atom_output_info outputs[OUTPUTS];
    const size_t count = atom_outputs(outputs, OUTPUTS);
    size_t at = 0;
    while (at < count && !same_text(outputs[at].name, output)) {
        at++;
    }
    if (at == count) {
        return false;
    }
    char name[64];
    snprintf(name, sizeof name, "org.tamlinux.lets.%s", self->name);
    const struct atom_layer_panel options = {
        .name = name,
        .output = outputs[at].id,
        .edge = same_text(edge, "bottom") ? ATOM_ANCHOR_BOTTOM : ATOM_ANCHOR_TOP,
        .x = (int)tam_link_long(msg, "x", 0, 1 << 20, -1),
        .bar = (int)tam_link_long(msg, "bar", 0, 1024, 0),
        .gap = (int)tam_link_long(msg, "gap", 0, 1024, 0),
        .min_width = self->width,
        .lost = panel_lost,
    };
    panel.window = atom_layer_panel_add(&options);
    if (panel.window == NULL ||
        atom_win_key(panel.window, 0, ATOM_KEY_ESC, escape, NULL) != 0) {
        return false;
    }
    atom_widget *body = atom_box_add(panel.window, ATOM_VERTICAL);
    if (body == NULL) {
        return false;
    }
    if (self->popup_look) {
        struct atom_theme theme = *atom_theme_get();
        atom_theme_load_string(&theme, "[style]\n"
            "window.applet-popup.bg = #00000000\n"
            "window.applet-popup.padding = 0\n");
        atom_theme_set(&theme);
        if (atom_layer_alpha_enable(panel.window) != 0) {
            return false;
        }
        atom_style(panel.window, "applet-popup");
        atom_style(body, "card");
    }
    atom_box_padding_set(body, 8);
    atom_box_spacing_set(body, 4);
    atom_expand(body, 1, 1);
    panel.has_back = tam_link_long(msg, "back", 0, 1, 0) != 0;
    atom_win_hover_set(panel.window, panel_hover, NULL);
    atom_win_click_set(panel.window, panel_clicked, NULL);
    atom_win_key_filter_set(panel.window, panel_key, NULL);
    atom_guide_bind(panel.window, show_guide, NULL);
    return self->panel(body);
}

static void open_panel(const tam_link_msg_t *msg) {
    close_panel();
    panel.serial = tam_link_long(msg, "serial", 0, INT32_MAX, 0);
    panel.hover = tam_link_long(msg, "hover", 0, 1, 0) != 0;
    if (build_panel(msg)) {
        send_panel(panel.serial, "open");
        return;
    }
    fprintf(stderr, "%s: cannot open the panel: %s\n", self->process,
        *atom_error() != '\0' ? atom_error() : "unknown display");
    close_panel();
    send_panel(panel.serial, "closed");
}

/* The applet's settings as the dock wrote them in a message, if any. */
static void read_settings(const char *json) {
    tam_jtree *entry = json == NULL ? NULL :
        tam_jtree_parse_strict(json, strlen(json), TAM_JTREE_OBJECT);
    if (self->settings != NULL) {
        self->settings(entry);
    }
    tam_jtree_put(entry);
}

bool applet_save(tam_jtree *values) {
    const char *json = tam_jtree_format(values, TAM_JTREE_COMPACT);
    return dock != NULL && json != NULL &&
        tam_link_send(dock, "save", "json", json, NULL) == 0;
}

static void hello(const tam_link_msg_t *msg) {
    if (strcmp(msg->name, "hello") != 0 ||
        tam_link_long(msg, "version", 1, INT32_MAX, 0) != VERSION_SPOKEN) {
        fprintf(stderr, "%s: this tam-dock speaks another version\n", self->process);
        atom_quit(1);
        return;
    }
    started = true;
    tam_link_send(dock, "ready", "version", "1", "actions", self->actions, NULL);
    read_settings(tam_link_get(msg, "settings"));
    self->start();
}

/* The accepted calls are a list such as "refresh,next". */
static bool accepts(const char *name) {
    return tam_sv_list_contains(tam_sv_from_cstr(self->actions), ',', name);
}

static void on_message(tam_link_t *link, const tam_link_msg_t *msg, void *data) {
    (void)link;
    (void)data;
    if (!started) {
        hello(msg);
    } else if (strcmp(msg->name, "open") == 0) {
        open_panel(msg);
    } else if (strcmp(msg->name, "close") == 0) {
        close_panel();
    } else if (strcmp(msg->name, "pin") == 0) {
        panel.hover = false;
    } else if (strcmp(msg->name, "settings") == 0) {
        read_settings(tam_link_get(msg, "json"));
    } else if (strcmp(msg->name, "saved") == 0) {
        if (self->saved != NULL) {
            self->saved(tam_link_long(msg, "ok", 0, 1, 0) != 0);
        }
    } else if (strcmp(msg->name, "click") == 0) {
        const char *button = tam_link_get(msg, "button");
        if (self->click != NULL && button != NULL) {
            self->click(strcmp(button, "middle") == 0);
        }
        tam_link_send(dock, "done", NULL);
    } else if (strcmp(msg->name, "action") == 0) {
        const char *name = tam_link_get(msg, "name");
        if (name != NULL && accepts(name)) {
            self->action(name);
        }
        tam_link_send(dock, "done", NULL);
    }
    /* A newer dock may say more; ignore what is not known. */
}

static void on_end(tam_link_t *link, int error, void *data) {
    (void)link;
    (void)data;
    if (error != 0) {
        fprintf(stderr, "%s: connection to tam-dock: %s\n", self->process,
            strerror(error));
    }
    atom_quit(error != 0);
}

void applet_item_colored(const char *icon, const char *text, const char *style,
    bool shown, const char *color) {
    if (dock != NULL) {
        if (color != NULL && *color != '\0') {
            tam_link_send(dock, "item", "icon", icon, "text", text,
                "style", style, "shown", shown ? "1" : "0",
                "color", color, NULL);
        } else {
            tam_link_send(dock, "item", "icon", icon, "text", text,
                "style", style, "shown", shown ? "1" : "0", NULL);
        }
    }
}

void applet_item_phase(const char *icon, const char *text, const char *style,
    bool shown, int phase) {
    if (dock != NULL) {
        if (phase >= 0 && phase <= 999) {
            char buf[8];
            snprintf(buf, sizeof buf, "%d", phase);
            tam_link_send(dock, "item", "icon", icon, "text", text,
                "style", style, "shown", shown ? "1" : "0",
                "phase", buf, NULL);
        } else {
            applet_item(icon, text, style, shown);
        }
    }
}

void applet_item(const char *icon, const char *text, const char *style,
    bool shown) {
    applet_item_colored(icon, text, style, shown, NULL);
}

int applet_run(const struct applet *applet, int fd) {
    self = applet;
    prctl(PR_SET_NAME, applet->process);
    /* The connection to the display waits for the first panel. */
    atom_keep_running_set(true);
    dock = tam_link_new(atom_main_loop(), fd, on_message, on_end, NULL);
    if (dock == NULL) {
        perror(applet->process);
        return 1;
    }
    const int status = atom_run();
    close_panel();
    if (started) {
        applet->stop();
    }
    CLEAR(&dock, tam_link_free);
    atom_shutdown();
    return status;
}
