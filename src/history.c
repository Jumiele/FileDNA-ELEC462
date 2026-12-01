#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include "filedna.h"

typedef struct { long id; time_t when; char type[16]; char path[PATH_MAX]; char alert[32]; } Rec;

/* Event log format: "#filedna-log 2" switches the lines after it to escaped
 * paths (see fput_field). Lines before any header are format 1 (paths raw),
 * so logs written by older builds are still read correctly.
 * Returns 0 for an event, -1 for a header, comment or malformed line. */
static int parse(char *line, Rec *r, int *version) {
    line[strcspn(line, "\n")] = 0;
    if (line[0] == '#') {
        if (!strncmp(line, "#filedna-log ", 13)) *version = atoi(line + 13);
        return -1;
    }
    char *save, *a = strtok_r(line, "\t", &save), *b = strtok_r(NULL, "\t", &save);
    char *c = strtok_r(NULL, "\t", &save), *d = strtok_r(NULL, "\t", &save), *e = strtok_r(NULL, "\t", &save);
    if (!a || !b || !c || !d || !e) return -1;
    r->id = atol(a);
    r->when = atol(b);
    if (*version >= 2) field_unescape(d); /* path was written with fput_field */
    snprintf(r->type, sizeof r->type, "%s", c);
    snprintf(r->path, sizeof r->path, "%s", d);
    snprintf(r->alert, sizeof r->alert, "%s", e);
    return 0;
}

const char *alert_reason(const char *alert) {
    if (!strcmp(alert, "PROTECTED")) return "protected file";
    if (!strcmp(alert, "BURST")) return "burst of events";
    if (!strcmp(alert, "GAP")) return "evidence gap";
    if (!strcmp(alert, "MOVED_OUT")) return "directory left the monitored tree";
    return alert;
}

static void print_rec(const Rec *r, FILE *out) {
    char ts[32];
    fmt_time(r->when, ts, sizeof ts);
    int alert = strcmp(r->alert, "-") != 0;
    fprintf(out, "#%-4ld %s  %-11s %s%s%s\n", r->id, ts, r->type, r->path,
            alert ? "   [ALERT] " : "", alert ? alert_reason(r->alert) : "");
}

int history_show(const char *file, const char *type, long since_secs, FILE *out) {
    char lp[4096];
    log_path(lp, sizeof lp);
    FILE *f = fopen(lp, "r");
    if (!f) { fprintf(out, "No history yet (run 'filedna watch' first).\n"); return 0; }
    time_t now = time(NULL);
    char line[8192];
    int shown = 0, ver = 1;
    Rec r;
    while (fgets(line, sizeof line, f)) {
        if (parse(line, &r, &ver) < 0) continue;
        if (file && !strstr(r.path, file)) continue;
        if (type && strcasecmp(type, r.type)) continue;
        if (since_secs > 0 && now - r.when > since_secs) continue;
        print_rec(&r, out);
        shown++;
    }
    fclose(f);
    fprintf(out, "%d event(s)\n", shown);
    return shown;
}

int replay_show(long alert_id, int window_secs, FILE *out) {
    char lp[4096];
    log_path(lp, sizeof lp);
    FILE *f = fopen(lp, "r");
    if (!f) { fprintf(stderr, "no history\n"); return -1; }
    Rec *v = NULL;
    size_t n = 0, cap = 0;
    char line[8192];
    int ver = 1;
    Rec r;
    while (fgets(line, sizeof line, f)) {
        if (parse(line, &r, &ver) < 0) continue;
        if (n == cap) { cap = cap ? cap * 2 : 128; v = realloc(v, cap * sizeof *v); if (!v) die("realloc"); }
        v[n++] = r;
    }
    fclose(f);
    size_t at = n;
    for (size_t i = 0; i < n; i++) if (v[i].id == alert_id) at = i;
    if (at == n) { fprintf(stderr, "event #%ld not found\n", alert_id); free(v); return -1; }
    fprintf(out, "Incident replay around #%ld (+/- %d s)\n\n", alert_id, window_secs);
    for (size_t i = 0; i < n; i++) {
        long dt = (long)(v[i].when - v[at].when);
        if (dt < -window_secs || dt > window_secs) continue;
        fprintf(out, "%s%+4lds  ", i == at ? ">>" : "  ", dt);
        print_rec(&v[i], out);
    }
    free(v);
    return 0;
}

int report_write(const char *root, const char *snap_name, const char *outfile) {
    Snapshot base, now;
    snap_init(&base); snap_init(&now);
    if (snap_load(&base, snap_name) < 0) return -1;
    if (snap_scan(&now, root) < 0) { snap_free(&base); return -1; }
    FILE *f = fopen(outfile, "w");
    if (!f) { perror(outfile); snap_free(&base); snap_free(&now); return -1; }
    char ts[32];
    fmt_time(time(NULL), ts, sizeof ts);
    fprintf(f, "FileDNA incident report\nGenerated: %s\nDirectory: %s\nBaseline: %s\n\n", ts, now.root, snap_name);
    fprintf(f, "== Integrity check ==\n");
    int d = snap_diff(&base, &now, f);
    fprintf(f, d ? "%d difference(s) from baseline.\n" : "No differences. Directory matches baseline.\n", d);
    fprintf(f, "\n== Recorded alerts ==\n");
    char lp[4096];
    log_path(lp, sizeof lp);
    FILE *lf = fopen(lp, "r");
    int alerts = 0;
    if (lf) {
        char line[8192];
        int ver = 1;
        Rec r;
        while (fgets(line, sizeof line, lf)) {
            if (parse(line, &r, &ver) < 0 || !strcmp(r.alert, "-")) continue;
            print_rec(&r, f);
            alerts++;
        }
        fclose(lf);
    }
    if (!alerts) fprintf(f, "None.\n");
    fclose(f);
    snap_free(&base); snap_free(&now);
    return d;
}
