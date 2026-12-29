/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fred.agents: what the collectors recorded about each AI coding agent, and
 * the merge of those records with other computers'. agents.c shows them. */
#ifndef LETS_AGENTS_H
#define LETS_AGENTS_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/stat.h>

#include <tam.h>

#define AGENTS_VERSION "2.0.12"

enum { AGENTS_JSON_LIMIT = 262144, MAX_MODEL_ROWS = 4 };

enum limit_period {
    LIMIT_PERIOD_SHORT = 0,   /* session, hour, or minute window */
    LIMIT_PERIOD_WEEKLY = 1,  /* weekly / 7-day window */
    LIMIT_PERIOD_MONTHLY = 2, /* monthly / 30-day / billing cycle window */
    LIMIT_PERIOD_OTHER = 3,   /* unclassified fallback */
};

struct limit_window {
    char *title;
    double percent;
    char *reset_at;
    int64_t reset_ms;
    enum limit_period period;
};

struct balance_info {
    bool present;
    bool estimated;
    double remaining;
    double funded;
    double spent;
    char currency[16];
};

struct day_row {
    char date[16];
    int64_t count;
};

struct model_row {
    char *name;
    int64_t total, input, output, cache_read, cache_write;
};

struct provider {
    char *id;
    char *name;
    char *tier_label;
    char *usage_status;
    char *auth_help;
    char *limits_updated_at;
    bool limits_stale;
    bool has_prompt_stats;
    bool tokens_available;
    bool sync_enabled;
    int sync_device_count;
    int64_t today_prompts, today_sessions;
    int64_t total_prompts, total_sessions, active_days;
    struct balance_info balance;
    tam_vec_t limits;      /* struct limit_window */
    tam_vec_t recent_days; /* struct day_row */
    tam_vec_t models;      /* struct model_row, the largest first */
};

/* One file of the usage folder. */
struct local_record {
    char *id;
    struct stat stamp;
    tam_jtree *doc;
};

/* The syncMode, syncDir, syncFileName and syncDeviceId settings. */
struct sync_settings {
    bool enabled;
    char *dir, *file, *device;
};

int64_t json_i64(tam_jtree *object, const char *name);
bool json_flag(tam_jtree *object, const char *name, bool fallback);

/* Text for the panel; the caller frees it. */
int64_t parse_iso_ms(const char *iso);
char *format_token_count(int64_t n);
char *friendly_model_name(const char *id);
char *window_title(const char *label, const char *explicit_title);
char *format_timestamp(const char *iso);
char *reset_line(const char *reset_at, int64_t reset_ms, int64_t current_ms);
char *format_money(double value, const char *currency);
char *date_text(int64_t ms);
void day_label_and_tooltip(const struct provider *p, const struct day_row *day,
    bool is_today, char *short_out, size_t short_size, char **tip_out);

/* A provider from its record and, with sync, the merged numbers of all
 * computers, or NULL when the record has no id. */
struct provider *provider_build(tam_jtree *record, tam_jtree *synced,
    int synced_devices, int64_t current_ms);
void provider_free(struct provider *p);
bool provider_has_data(const struct provider *p);
const struct limit_window *binding_window(const struct provider *p);
enum limit_period window_period(const char *label);
bool provider_remaining_pct(const struct provider *p, double *out_pct);
bool aggregate_remaining_pct(const tam_vec_t *providers, double *out_avg,
    size_t *out_count);
void remaining_color_hex(double avg_pct, char out[8]);
bool provider_balance_alarming(const struct provider *p);
bool provider_alarming(const struct provider *p);

/* Bring records, a vector of struct local_record pointers sorted by id, up to
 * date with the files in dir. True when something changed. */
bool records_rescan(tam_vec_t *records, const char *dir);
void records_free(tam_vec_t *records);

bool parse_sync_enabled(tam_jtree *value);
/* Write this computer's snapshot and merge every snapshot in the folder.
 * *merged is NULL when sync is off; *status is NULL unless something failed.
 * disabled holds a member for each provider that is off. */
void sync_run(const struct sync_settings *sync, const tam_vec_t *records,
    tam_jtree *disabled, tam_jtree **merged, const char **status);
tam_jtree *aggregate_snapshots(const tam_vec_t *snapshots, int64_t current_ms);

#endif
