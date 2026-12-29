/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Owned strings and small conversions the applets share. */
#ifndef LETS_TEXT_H
#define LETS_TEXT_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <tam.h>

/* Freed when it goes out of scope. */
#define OWNED __attribute__((cleanup(lets_free)))
#define CLEAR(address, destroy) \
    do { destroy(*(address)); *(address) = NULL; } while (0)
/* Each argument is evaluated once, so it may be a call (bugs/B1). */
#define MIN(a, b) __extension__ ({ \
    __typeof__(a) min_a = (a); \
    __typeof__(b) min_b = (b); \
    min_a < min_b ? min_a : min_b; })
#define MAX(a, b) __extension__ ({ \
    __typeof__(a) max_a = (a); \
    __typeof__(b) max_b = (b); \
    max_a > max_b ? max_a : max_b; })
#define CLAMP(x, low, high) MAX(low, MIN(x, high))

static inline void lets_free(void *address) {
    free(*(void **)address);
}

/* NULL only when memory runs out. */
char *format(const char *fmt, ...) TAM_PRINTF(1, 2);
/* NULL equals only NULL. */
bool same_text(const char *a, const char *b);
/* A copy of at most limit bytes without control characters or surrounding
 * spaces, for text from a file or a server. */
char *plain(const char *text, size_t limit);
/* Percent-encoded for a URL, except letters, digits, -._~ and kept. */
char *url_escape(const char *text, const char *kept);
/* Now, in milliseconds since the epoch. */
int64_t wall_ms(void);

#endif
