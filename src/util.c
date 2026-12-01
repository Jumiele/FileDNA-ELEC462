#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include "filedna.h"

static char g_dir[4096] = ".filedna";

_Noreturn void die(const char *msg) {
    perror(msg);
    exit(1);
}

char *xstrdup(const char *s) {
    char *p = strdup(s);
    if (!p) die("strdup");
    return p;
}

int ensure_dir(const char *path) {
    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (mkdir(tmp, 0755) < 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) < 0 && errno != EEXIST) return -1;
    return 0;
}

const char *data_dir(void) { return g_dir; }
void set_data_dir(const char *d) { snprintf(g_dir, sizeof g_dir, "%s", d); }

void snap_path(char *out, size_t n, const char *name) {
    snprintf(out, n, "%s/snapshots/%s.snap", g_dir, name);
}

void log_path(char *out, size_t n) {
    snprintf(out, n, "%s/events.log", g_dir);
}

void fmt_time(time_t t, char *out, size_t n) {
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, n, "%Y-%m-%d %H:%M:%S", &tm);
}

int path_join(char *out, size_t n, const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    size_t need = la + (lb ? 1 + lb : 0) + 1;
    if (need > n) { errno = ENAMETOOLONG; return -1; }
    memcpy(out, a, la);
    if (lb) {
        out[la] = '/';
        memcpy(out + la + 1, b, lb);
    }
    out[need - 1] = 0;
    return 0;
}

void fput_field(FILE *f, const char *s) {
    for (; *s; s++) {
        switch (*s) {
        case '\\': fputs("\\\\", f); break;
        case '\t': fputs("\\t", f); break;
        case '\n': fputs("\\n", f); break;
        case '\r': fputs("\\r", f); break;
        default: fputc(*s, f);
        }
    }
}

void field_unescape(char *s) {
    char *w = s;
    for (const char *r = s; *r; r++) {
        if (*r == '\\' && r[1]) {
            r++;
            switch (*r) {
            case 't': *w++ = '\t'; break;
            case 'n': *w++ = '\n'; break;
            case 'r': *w++ = '\r'; break;
            default: *w++ = *r; /* "\\" and anything unknown */
            }
        } else {
            *w++ = *r;
        }
    }
    *w = 0;
}

int snap_name_ok(const char *name) {
    if (!*name) return 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p == '/' || *p < 0x20 || *p == 0x7f) return 0;
    return 1;
}
