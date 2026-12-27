/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "text.h"

#include <stdarg.h>
#include <stdio.h>
#include <time.h>

#include <tam_uni.h>

char *format(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    char *text = NULL;
    const int length = vasprintf(&text, fmt, args);
    va_end(args);
    return length < 0 ? NULL : text;
}

bool same_text(const char *a, const char *b) {
    return a == b || (a != NULL && b != NULL && strcmp(a, b) == 0);
}

char *plain(const char *text, size_t limit) {
    size_t n = strnlen(text, limit);
    /* A cut character is dropped whole; anything else invalid, all of it. */
    while (n > 0 && ((unsigned char)text[n] & 0xc0) == 0x80) {
        n--;
    }
    if (!tam_utf8_valid(text, n)) {
        n = 0;
    }
    while (n > 0 && (unsigned char)*text <= ' ') {
        text++;
        n--;
    }
    while (n > 0 && ((unsigned char)text[n - 1] <= ' ' || text[n - 1] == 127)) {
        n--;
    }
    char *copy = strndup(text, n);
    for (char *p = copy; p != NULL && *p != '\0'; p++) {
        if ((unsigned char)*p < ' ' || *p == 127) {
            *p = ' ';
        }
    }
    return copy;
}

char *url_escape(const char *text, const char *kept) {
    char *out = malloc(3 * strlen(text) + 1), *to = out;
    for (; out != NULL && *text != '\0'; text++) {
        const unsigned char c = (unsigned char)*text;
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') || strchr("-._~", c) != NULL ||
            strchr(kept, c) != NULL) {
            *to++ = (char)c;
        } else {
            to += sprintf(to, "%%%02X", c);
        }
    }
    if (out != NULL) {
        *to = '\0';
    }
    return out;
}

int64_t wall_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}
