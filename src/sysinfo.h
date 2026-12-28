/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fred.sysinfo: what the computer is and how it is doing. sysinfo-data.c
 * reads it; sysinfo.c shows it. */
#ifndef LETS_SYSINFO_H
#define LETS_SYSINFO_H

#include <stdbool.h>
#include <stddef.h>

#include <tam.h>

/* The number named key in object, or false when it is missing or no number. */
bool sysinfo_number(tam_jtree *object, const char *key, double *value);

/* "1d 2h 15m", or "1h 30m"; freed by the caller. */
char *sysinfo_uptime(double seconds);
/* Percent busy between two readings of the first line of /proc/stat, or a
 * negative number when they say nothing. */
double sysinfo_cpu_usage(const double *previous, const double *current, size_t n);

/* Read the computer now. profile is the power profile when the service named
 * one, else NULL or "". force reads the hardware again rather than from the
 * private cache. The caller owns the result. */
tam_jtree *sysinfo_probe(const char *profile, bool force);

#endif
