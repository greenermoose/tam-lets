/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The calendar's model: dates, settings, events and the words for its
 * helpers. calendar.c draws the panel. */
#ifndef LETS_CALENDAR_H
#define LETS_CALENDAR_H

#include <stdbool.h>
#include <tam_jtree.h>
#include <tam_time.h>

extern const char *const calendar_weekdays[7]; /* Monday first */

/* A field of an object, borrowed; its text, or fallback; and how many events
 * an array holds, at most 5000. */
tam_jtree *calendar_member(tam_jtree *object, const char *name);
const char *calendar_string(tam_jtree *object, const char *name,
    const char *fallback);
size_t calendar_count(tam_jtree *events);

/* The date of "2026-12-28". False for anything else. */
bool calendar_day(const char *key, tam_date_t *date);
void calendar_key(tam_date_t date, char key[11]);
/* "Monday, December 28" and, with year, ", 2026". */
void calendar_long_date(tam_date_t date, bool year, char *text, size_t size);
const char *calendar_month_name(int month);
int calendar_iso_week(tam_date_t date);

bool calendar_event_on_day(tam_jtree *event, const char *day);
/* 0 is Sunday. From the entry, or from the locale. */
int calendar_week_start(tam_jtree *entry);
/* Stock Model.js rules. 0 means unset; expectancy defaults to 90. */
int calendar_birth_year(tam_jtree *value, int current_year);
int calendar_life_expectancy(tam_jtree *value);
double calendar_year_progress(int year, int month, int day);
double calendar_life_progress(int age, int expectancy);
bool calendar_journal_args(const char *day, bool quick, const char *argv[4]);
bool calendar_meeting_url_ok(const char *url);
bool calendar_time_ok(const char *hhmm);
/* The day's events as Markdown, or NULL. Caller frees. */
char *calendar_markdown(tam_jtree *events, const char *day, const char *account);

enum { CALENDAR_ADD_WORDS = 8 };
/* The words after manage-event.lua, NULL-terminated; false when the day,
 * title or times are no good. Free the words with calendar_words_free. */
bool calendar_add_args(const char *day, const char *title, bool all_day,
    const char *start, const char *end, const char *location,
    char *argv[CALENDAR_ADD_WORDS]);
void calendar_words_free(char *argv[CALENDAR_ADD_WORDS]);

/* Whether two absolute paths name the same file, without reading either. */
bool calendar_same_path(const char *a, const char *b);
/* The events document in dir, or NULL. */
tam_jtree *calendar_read_cache(const char *dir);

#endif
