/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Forecast requests, the private caches that hold their answers, and what the
 * applets read from both. */
#ifndef LETS_FORECAST_IO_H
#define LETS_FORECAST_IO_H

#include <stdbool.h>

#include <tam.h>

/* A JSON object, or NULL. */
tam_jtree *forecast_parse(const char *bytes, size_t n);
/* A folder only we can read, or -1. The caller closes it. */
int forecast_cache_open(const char *path);
/* A regular file of ours in dir; private refuses one that others can read. */
tam_jtree *forecast_cache_read(int dir, const char *name, size_t cap,
    bool private);
void forecast_cache_write(const char *path, const char *name, size_t cap,
    tam_jtree *cache);
/* The full path of a Tamlinux command, freed by the caller, or NULL. */
char *forecast_helper(const char *command);
/* Run a program with an empty environment, or for a desktop helper with the
 * session's names and paths. */
tam_exec_proc_t *forecast_start(const char *const args[], int ms, size_t cap,
    bool desktop_helper, tam_exec_done_fn done, void *data);
tam_exec_proc_t *forecast_fetch(const char *url, unsigned seconds, size_t cap,
    tam_exec_done_fn done, void *data);
/* Call changed when the file path in folder changes. The folder is made if
 * need be, because it has to exist to be watched. */
void forecast_watch(tam_watch_t *watcher, const char *folder, const char *path,
    tam_watch_fn changed);

/* Parts of an answer, which may be of any type or missing: NULL, at most
 * limit items, "" and NAN stand for what is not there. */
tam_jtree *key(tam_jtree *object, const char *name);
tam_jtree *at(tam_jtree *array, size_t i);
size_t count(tam_jtree *array, size_t limit);
const char *str(tam_jtree *value);
double number(tam_jtree *value);

bool coordinates(double lat, double lon);
/* "latitude,longitude" without trailing zeros, freed by the caller. */
char *coordinate_text(double lat, double lon);
/* Read what a person typed as two coordinates. */
bool read_coordinates(const char *text, double *lat, double *lon);

#endif
