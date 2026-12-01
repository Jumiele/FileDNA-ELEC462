#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <ncurses.h>
#include <dirent.h>
#include <limits.h>
#include <unistd.h>
#include <sys/stat.h>
#include "filedna.h"

#define RING 1000
#define NTYPES 9
#define SPARK 30

enum { C_ALERT = 1, C_OK, C_WARN, C_INFO, C_BAR, C_DIM, C_TITLE };

static const char *TYPES[NTYPES] = { "CREATE", "MODIFY", "DELETE", "RENAME_FROM", "RENAME_TO", "ATTRIB", "BURST", "OVERFLOW", "ALL" };

/* ---------- shared event store (watcher thread -> UI thread) ---------- */
typedef struct {
    long id;
    time_t when;
    char type[16];
    char path[PATH_MAX];
    char alert[16]; /* alert code from the log ("PROTECTED", ...), "" if none */
} Row;

static Row ring[RING];
static int r_count, r_start;
static long total_events, total_alerts, type_count[NTYPES];
static time_t spark_stamp[SPARK];
static int spark_cnt[SPARK];
static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
static atomic_int watcher_done; /* set by the watcher thread, read by the UI thread */

typedef struct { const char *root, *protect; int bn, bs, rc; } Args; /* rc: written by watcher before watcher_done */

static void sink(long id, time_t when, const char *type, const char *path, const char *alert, void *ud) {
    (void)ud;
    pthread_mutex_lock(&mx);
    int slot = (r_start + r_count) % RING;
    if (r_count == RING) r_start = (r_start + 1) % RING;
    else r_count++;
    Row *r = &ring[slot];
    r->id = id; r->when = when;
    snprintf(r->alert, sizeof r->alert, "%s", strcmp(alert, "-") ? alert : "");
    snprintf(r->type, sizeof r->type, "%s", type);
    snprintf(r->path, sizeof r->path, "%s", path);
    total_events++;
    if (r->alert[0]) total_alerts++;
    for (int i = 0; i < NTYPES - 1; i++) if (!strcmp(TYPES[i], type)) type_count[i]++;
    int b = (int)(when % SPARK);
    if (spark_stamp[b] != when) { spark_stamp[b] = when; spark_cnt[b] = 0; }
    spark_cnt[b]++;
    pthread_mutex_unlock(&mx);
}

static void *watcher(void *p) {
    Args *a = p;
    a->rc = watch_run_ex(a->root, a->protect, a->bn, a->bs, sink, NULL);
    atomic_store(&watcher_done, 1);
    return NULL;
}

/* ---------- scrollable list ---------- */
typedef struct { char t[360]; int color; long id; } Line;
typedef struct { Line *l; int n, cap, cur, top; } View;

static void view_clear(View *v) { v->n = 0; }

static void view_add(View *v, int color, long id, const char *fmt, ...) {
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 128;
        v->l = realloc(v->l, (size_t)v->cap * sizeof *v->l);
        if (!v->l) die("realloc");
    }
    Line *ln = &v->l[v->n++];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ln->t, sizeof ln->t, fmt, ap);
    va_end(ap);
    ln->color = color; ln->id = id;
}

static void view_draw(View *v, int y, int x, int h, int w, int active) {
    if (v->cur >= v->n) v->cur = v->n - 1;
    if (v->cur < 0) v->cur = 0;
    if (v->cur < v->top) v->top = v->cur;
    if (v->cur >= v->top + h) v->top = v->cur - h + 1;
    for (int i = 0; i < h && v->top + i < v->n; i++) {
        Line *ln = &v->l[v->top + i];
        int sel = active && v->top + i == v->cur;
        int attr = (ln->color ? COLOR_PAIR(ln->color) : 0) | (ln->color == C_ALERT ? A_BOLD : 0);
        if (sel) attr |= A_REVERSE;
        attron(attr);
        mvhline(y + i, x, ' ', w);
        mvaddnstr(y + i, x, ln->t, w);
        attroff(attr);
    }
}

static int view_key(View *v, int ch, int h) {
    switch (ch) {
    case KEY_UP: case 'k': v->cur--; return 1;
    case KEY_DOWN: case 'j': v->cur++; return 1;
    case KEY_PPAGE: v->cur -= h; return 1;
    case KEY_NPAGE: v->cur += h; return 1;
    case KEY_HOME: case 'g': v->cur = 0; return 1;
    case KEY_END: case 'G': v->cur = v->n - 1; return 1;
    }
    return 0;
}

/* ---------- helpers ---------- */
static int type_color(const char *t, int alert) {
    if (alert) return C_ALERT;
    if (!strcmp(t, "CREATE") || !strcmp(t, "RENAME_TO")) return C_OK;
    if (!strcmp(t, "DELETE") || !strcmp(t, "RENAME_FROM")) return C_WARN;
    if (!strcmp(t, "ATTRIB")) return C_INFO;
    return 0;
}

static void box_title(int y, int x, int h, int w, const char *title) {
    attron(COLOR_PAIR(C_DIM));
    mvaddch(y, x, ACS_ULCORNER); mvhline(y, x + 1, ACS_HLINE, w - 2); mvaddch(y, x + w - 1, ACS_URCORNER);
    mvvline(y + 1, x, ACS_VLINE, h - 2); mvvline(y + 1, x + w - 1, ACS_VLINE, h - 2);
    mvaddch(y + h - 1, x, ACS_LLCORNER); mvhline(y + h - 1, x + 1, ACS_HLINE, w - 2); mvaddch(y + h - 1, x + w - 1, ACS_LRCORNER);
    attroff(COLOR_PAIR(C_DIM));
    attron(A_BOLD);
    mvprintw(y, x + 2, " %s ", title);
    attroff(A_BOLD);
}

static void split_lines(View *v, char *text, int (*colorize)(const char *)) {
    for (char *save, *t = strtok_r(text, "\n", &save); t; t = strtok_r(NULL, "\n", &save)) {
        long id = t[0] == '#' ? atol(t + 1) : 0;
        view_add(v, colorize ? colorize(t) : 0, id, "%s", t);
    }
}

static int color_diff(const char *s) {
    if (strstr(s, " + CREATED")) return C_OK;
    if (strstr(s, " - DELETED")) return C_ALERT;
    if (strstr(s, " ~ MODIFIED")) return C_WARN;
    if (strstr(s, " ! PERMS")) return C_INFO;
    if (strstr(s, " ? UNREADABLE")) return C_WARN;
    return 0;
}

static int color_hist(const char *s) {
    if (strstr(s, "[ALERT]")) return C_ALERT;
    if (strstr(s, " CREATE ") || strstr(s, " RENAME_TO ")) return C_OK;
    if (strstr(s, " DELETE ") || strstr(s, " RENAME_FROM ")) return C_WARN;
    return 0;
}

static void popup(const char *title, const char *text) {
    View v = {0};
    char *copy = xstrdup(text);
    split_lines(&v, copy, NULL);
    for (;;) {
        int rows, cols;
        getmaxyx(stdscr, rows, cols);
        erase();
        attron(COLOR_PAIR(C_TITLE) | A_BOLD);
        mvhline(0, 0, ' ', cols);
        mvprintw(0, 1, " %s ", title);
        attroff(COLOR_PAIR(C_TITLE) | A_BOLD);
        view_draw(&v, 1, 1, rows - 2, cols - 2, 0);
        attron(COLOR_PAIR(C_TITLE));
        mvhline(rows - 1, 0, ' ', cols);
        mvprintw(rows - 1, 1, " Up/Down/PgUp/PgDn scroll    Esc or q: back ");
        attroff(COLOR_PAIR(C_TITLE));
        refresh();
        int ch = getch();
        if (ch == 27 || ch == 'q' || ch == '\n') break;
        if (view_key(&v, ch, rows - 3)) {
            int maxtop = v.n - (rows - 2);
            if (v.cur < 0) v.cur = 0;
            if (v.cur > v.n - 1) v.cur = v.n - 1;
            (void)maxtop;
        }
    }
    free(v.l);
    free(copy);
}

static void prompt(const char *label, char *buf, int n) {
    int rows, cols;
    getmaxyx(stdscr, rows, cols);
    move(rows - 1, 0);
    attron(COLOR_PAIR(C_TITLE));
    mvhline(rows - 1, 0, ' ', cols);
    mvprintw(rows - 1, 1, " %s ", label);
    attroff(COLOR_PAIR(C_TITLE));
    echo(); curs_set(1); timeout(-1);
    move(rows - 1, (int)strlen(label) + 3);
    getnstr(buf, n - 1);
    noecho(); curs_set(0); timeout(150);
}

/* ---------- application state ---------- */
typedef struct {
    char path[PATH_MAX];
    char status;            /* '=' same  '~' modified  '+' new  '-' deleted  '!' permissions */
    char hb[17], hn[17];
    long long sb, sn;
    unsigned mb, mn;
    time_t mt;
    char kind;
} FInfo;

typedef struct {
    const char *root;
    const char *protect;
    int tab;
    char msg[200];
    time_t msg_until;
    /* live */
    View live;
    int follow, live_alerts;
    /* integrity */
    View integ;
    char integ_status[160];
    int integ_diffs;
    /* time machine */
    View snaps, diff;
    char snap_name[64][96];
    int snap_n, mark_a, mark_b;
    /* history */
    View hist;
    char hist_file[128];
    int hist_type, hist_alerts;
    /* files */
    View files;
    FInfo *fi;
    int fi_n, files_changed_only;
    int files_have_base;
} App;

static void notify(App *a, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(a->msg, sizeof a->msg, fmt, ap);
    va_end(ap);
    a->msg_until = time(NULL) + 5;
}

/* ---------- error messages while ncurses owns the screen ----------
 * Library code reports problems with perror()/fprintf(stderr). Written to the
 * terminal they would land in the middle of the ncurses screen, so while the
 * UI runs, fd 2 is redirected (dup2) into a non-blocking pipe. The UI thread
 * drains it every tick and shows the last line in the status bar. */
static int err_rd = -1, saved_err = -1;
static char last_err[512];

static void capture_stderr(void) {
    int p[2];
    if (pipe2(p, O_CLOEXEC | O_NONBLOCK) < 0) return;
    fflush(stderr);
    saved_err = dup(STDERR_FILENO);
    if (saved_err < 0 || dup2(p[1], STDERR_FILENO) < 0) {
        if (saved_err >= 0) close(saved_err);
        saved_err = -1;
        close(p[0]);
        close(p[1]);
        return;
    }
    close(p[1]);
    err_rd = p[0];
}

static void drain_stderr(App *a) {
    static char line[sizeof last_err];
    static size_t ll;
    char buf[2048];
    ssize_t n;
    if (err_rd < 0) return;
    while ((n = read(err_rd, buf, sizeof buf)) > 0)
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] != '\n') {
                if (ll < sizeof line - 1) line[ll++] = buf[i];
                continue;
            }
            if (!ll) continue;
            line[ll] = 0;
            ll = 0;
            snprintf(last_err, sizeof last_err, "%s", line);
            if (a) notify(a, "! %s", line);
        }
}

static void restore_stderr(void) {
    if (saved_err < 0) return;
    fflush(stderr);
    dup2(saved_err, STDERR_FILENO);
    close(saved_err);
    saved_err = -1;
    close(err_rd);
    err_rd = -1;
}

static void refresh_integrity(App *a) {
    view_clear(&a->integ);
    Snapshot base, now;
    snap_init(&base); snap_init(&now);
    if (snap_load(&base, "baseline") < 0) {
        snprintf(a->integ_status, sizeof a->integ_status, "NO BASELINE - press b to save one");
        a->integ_diffs = -1;
    } else if (snap_scan(&now, a->root) == 0) {
        char *buf = NULL;
        size_t len = 0;
        FILE *m = open_memstream(&buf, &len);
        int d = snap_diff(&base, &now, m);
        fclose(m);
        split_lines(&a->integ, buf, color_diff);
        free(buf);
        a->integ_diffs = d;
        if (d) snprintf(a->integ_status, sizeof a->integ_status, "CHANGED - %d difference(s) from baseline", d);
        else snprintf(a->integ_status, sizeof a->integ_status, "OK - directory matches baseline (%zu files)", now.n);
    }
    snap_free(&base); snap_free(&now);
}

static void refresh_snaps(App *a) {
    a->snap_n = 0;
    char dir[4096];
    snprintf(dir, sizeof dir, "%s/snapshots", data_dir());
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) && a->snap_n < 64) {
            size_t l = strlen(de->d_name);
            if (l > 5 && !strcmp(de->d_name + l - 5, ".snap")) {
                snprintf(a->snap_name[a->snap_n], sizeof a->snap_name[0], "%.*s", (int)(l - 5), de->d_name);
                a->snap_n++;
            }
        }
        closedir(d);
    }
    for (int i = 0; i < a->snap_n; i++)
        for (int j = i + 1; j < a->snap_n; j++)
            if (strcmp(a->snap_name[i], a->snap_name[j]) > 0) {
                char t[96];
                memcpy(t, a->snap_name[i], sizeof t);
                memcpy(a->snap_name[i], a->snap_name[j], sizeof t);
                memcpy(a->snap_name[j], t, sizeof t);
            }
    view_clear(&a->snaps);
    for (int i = 0; i < a->snap_n; i++) {
        Snapshot s;
        snap_init(&s);
        char ts[32] = "?";
        size_t files = 0;
        if (snap_load(&s, a->snap_name[i]) == 0) { fmt_time(s.taken, ts, sizeof ts); files = s.n; }
        snap_free(&s);
        view_add(&a->snaps, 0, i, "[%c] %-18s %s   %zu files",
                 i == a->mark_a ? 'A' : i == a->mark_b ? 'B' : ' ', a->snap_name[i], ts, files);
    }
    if (a->snap_n == 0) view_add(&a->snaps, C_DIM, -1, "No snapshots yet. Press s to take one.");
}

static void refresh_diff(App *a) {
    view_clear(&a->diff);
    if (a->mark_a < 0 || a->mark_b < 0) {
        view_add(&a->diff, C_DIM, 0, "Select two snapshots with Space (first = A, second = B).");
        return;
    }
    Snapshot x, y;
    snap_init(&x); snap_init(&y);
    if (snap_load(&x, a->snap_name[a->mark_a]) == 0 && snap_load(&y, a->snap_name[a->mark_b]) == 0) {
        char *buf = NULL;
        size_t len = 0;
        FILE *m = open_memstream(&buf, &len);
        int d = snap_diff(&x, &y, m);
        fclose(m);
        view_add(&a->diff, C_INFO, 0, "%s  ->  %s : %d difference(s)", a->snap_name[a->mark_a], a->snap_name[a->mark_b], d);
        split_lines(&a->diff, buf, color_diff);
        free(buf);
    }
    snap_free(&x); snap_free(&y);
}

static void refresh_history(App *a) {
    view_clear(&a->hist);
    char *buf = NULL;
    size_t len = 0;
    FILE *m = open_memstream(&buf, &len);
    history_show(a->hist_file[0] ? a->hist_file : NULL,
                 a->hist_type < NTYPES - 1 ? TYPES[a->hist_type] : NULL, 0, m);
    fclose(m);
    View tmp = {0};
    split_lines(&tmp, buf, color_hist);
    for (int i = 0; i < tmp.n; i++) {
        if (tmp.l[i].id == 0) continue;
        if (a->hist_alerts && !strstr(tmp.l[i].t, "[ALERT]")) continue;
        view_add(&a->hist, tmp.l[i].color, tmp.l[i].id, "%s", tmp.l[i].t);
    }
    free(tmp.l); free(buf);
    a->hist.cur = a->hist.n - 1;
}

static void refresh_files(App *a) {
    view_clear(&a->files);
    free(a->fi); a->fi = NULL; a->fi_n = 0;
    Snapshot base, now;
    snap_init(&base); snap_init(&now);
    a->files_have_base = snap_load(&base, "baseline") == 0;
    if (snap_scan(&now, a->root) < 0) { snap_free(&base); return; }
    size_t cap = base.n + now.n + 1;
    a->fi = calloc(cap, sizeof *a->fi);
    size_t i = 0, j = 0;
    char prev[PATH_MAX] = "";
    while (i < base.n || j < now.n) {
        int c = i >= base.n ? 1 : j >= now.n ? -1 : strcmp(base.v[i].path, now.v[j].path);
        const Entry *x = c <= 0 ? &base.v[i] : NULL, *y = c >= 0 ? &now.v[j] : NULL;
        FInfo *f = &a->fi[a->fi_n];
        snprintf(f->path, sizeof f->path, "%s", (x ? x : y)->path);
        if (x) { snprintf(f->hb, sizeof f->hb, "%.16s", x->hash); f->sb = x->size; f->mb = x->mode; }
        if (y) { snprintf(f->hn, sizeof f->hn, "%.16s", y->hash); f->sn = y->size; f->mn = y->mode; f->mt = y->mtime; }
        f->kind = (y ? y : x)->kind;
        if (!a->files_have_base) f->status = '=';
        else if (c < 0) f->status = '-';
        else if (c > 0) f->status = '+';
        else if (!strcmp(x->hash, HASH_UNREADABLE) || !strcmp(y->hash, HASH_UNREADABLE)) f->status = '?';
        else if (x->kind != y->kind || strcmp(x->hash, y->hash)) f->status = '~';
        else if (x->mode != y->mode) f->status = '!';
        else f->status = '=';
        if (c <= 0) i++;
        if (c >= 0) j++;
        if (a->files_changed_only && f->status == '=') continue;
        /* directory header lines for a tree look */
        const char *p = f->path;
        int depth = 0;
        for (const char *sl = strchr(p, '/'); sl; sl = strchr(sl + 1, '/')) {
            size_t len = (size_t)(sl - p) + 1;
            if (strncmp(prev, p, len) != 0) {
                const char *start = sl;
                while (start > p && start[-1] != '/') start--;
                view_add(&a->files, C_INFO, -1, "%*s%.*s/", depth * 2 + 1, "", (int)(sl - start), start);
            }
            depth++;
        }
        snprintf(prev, sizeof prev, "%s", f->path);
        a->fi_n++;
        const char *base_name = strrchr(f->path, '/');
        base_name = base_name ? base_name + 1 : f->path;
        int col = f->status == '+' ? C_OK : f->status == '-' ? C_ALERT : f->status == '~' || f->status == '?' ? C_WARN : f->status == '!' ? C_INFO : 0;
        const char *label = f->status == '+' ? "NEW" : f->status == '-' ? "DELETED" : f->status == '~' ? "MODIFIED" : f->status == '!' ? "PERMS" : f->status == '?' ? "NO ACCESS" : "ok"; /* fits the 9-wide column */
        char ts[32] = "";
        if (f->mt) fmt_time(f->mt, ts, sizeof ts);
        view_add(&a->files, col, a->fi_n - 1, "%*s%s%-*s %-9s %9lld  %s", depth * 2 + 1, "", f->kind == 'l' ? "@" : "",
                 40 - depth * 2 > 8 ? 40 - depth * 2 : 8, base_name, label, f->status == '-' ? f->sb : f->sn, ts);
    }
    snap_free(&base); snap_free(&now);
}

static void do_baseline(App *a) {
    Snapshot s;
    snap_init(&s);
    if (snap_scan(&s, a->root) == 0 && snap_save(&s, "baseline") == 0) notify(a, "Baseline saved (%zu files)", s.n);
    else notify(a, "Could not save baseline");
    snap_free(&s);
    refresh_integrity(a);
    refresh_snaps(a);
}

static void do_snapshot(App *a) {
    char name[64] = "", def[64];
    prompt("Snapshot name (empty = timestamp):", name, sizeof name);
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(def, sizeof def, "snap-%H%M%S", &tm);
    for (char *c = name; *c; c++) if (*c == '/' || *c == ' ') *c = '_';
    const char *use = name[0] ? name : def;
    Snapshot s;
    snap_init(&s);
    if (snap_scan(&s, a->root) == 0 && snap_save(&s, use) == 0) notify(a, "Snapshot '%s' saved (%zu files)", use, s.n);
    else notify(a, "Could not save snapshot");
    snap_free(&s);
    refresh_snaps(a);
}

/* ---------- drawing ---------- */
#define NTABS 5
static const char *TAB_NAMES[] = { "Live", "Integrity", "Files", "Time Machine", "History" };
static const char *TAB_SHORT[] = { "Live", "Integ", "Files", "Time", "Hist" };

/* Row 0: title and the five tabs (73 columns with full names, so they fit at
 * 80; short names below that). Row 1: watched folder and LIVE/STOPPED clock. */
static void draw_header(App *a, int cols) {
    attron(COLOR_PAIR(C_TITLE));
    mvhline(0, 0, ' ', cols);
    attron(A_BOLD);
    mvprintw(0, 1, " FileDNA ");
    attroff(A_BOLD);
    int need = 11;
    for (int i = 0; i < NTABS; i++) need += (int)strlen(TAB_NAMES[i]) + 5;
    const char **names = need <= cols ? TAB_NAMES : TAB_SHORT;
    int x = 11;
    for (int i = 0; i < NTABS; i++) {
        if (i == a->tab) attron(A_REVERSE | A_BOLD);
        mvprintw(0, x, " %d %s ", i + 1, names[i]);
        if (i == a->tab) attroff(A_REVERSE | A_BOLD);
        x += (int)strlen(names[i]) + 5;
    }
    attroff(COLOR_PAIR(C_TITLE));
    char ts[32];
    fmt_time(time(NULL), ts, sizeof ts);
    attron(COLOR_PAIR(C_DIM));
    int room = cols - 30; /* keep the end of a long path: it names the folder */
    size_t rl = strlen(a->root);
    if (room > 3 && rl > (size_t)room) mvprintw(1, 1, "Watching: ...%s", a->root + rl - (size_t)(room - 3));
    else mvprintw(1, 1, "Watching: %.*s", room, a->root);
    attroff(COLOR_PAIR(C_DIM));
    int stopped = atomic_load(&watcher_done);
    attron(COLOR_PAIR(stopped ? C_ALERT : C_OK) | A_BOLD);
    mvprintw(1, cols - 17, "%s %s", stopped ? "STOPPED" : "LIVE   ", ts + 11);
    attroff(COLOR_PAIR(stopped ? C_ALERT : C_OK) | A_BOLD);
}

static void draw_footer(App *a, int rows, int cols) {
    static const char *keys[] = {
        " a alerts  f follow  Enter details  c check  r report  s snap  ? help  q quit ", /* <= 80 cols */
        " b baseline   c re-check   r report   ? help   q quit ",
        " c changed only   r rescan   Enter file details   b baseline   ? help   q quit ",
        " Space mark A/B   s snapshot   x clear marks   Tab switch pane   ? help  q quit ",
        " / search file  t type  a alerts only  Enter replay  l reload  ? help  q quit " };
    attron(COLOR_PAIR(C_TITLE));
    mvhline(rows - 1, 0, ' ', cols);
    mvaddnstr(rows - 1, 0, keys[a->tab], cols);
    attroff(COLOR_PAIR(C_TITLE));
    if (a->msg[0]) {
        int col = a->msg[0] == '!' ? C_ALERT : C_OK; /* "! ..." = captured error message */
        attron(COLOR_PAIR(col) | A_BOLD);
        mvhline(rows - 2, 0, ' ', cols);
        mvprintw(rows - 2, 1, " %.*s ", cols - 4, a->msg);
        attroff(COLOR_PAIR(col) | A_BOLD);
    }
}

static void draw_live(App *a, int rows, int cols) {
    int sw = cols >= 100 ? 36 : 0;
    int lw = cols - sw;
    int top = 3, h = rows - top - 3;
    box_title(top, 0, h, lw, "Events"); /* ends above the "Selected:" line */

    pthread_mutex_lock(&mx);
    view_clear(&a->live);
    for (int i = 0; i < r_count; i++) {
        int idx = (r_start + i) % RING;
        Row *r = &ring[idx];
        char ts[32];
        fmt_time(r->when, ts, sizeof ts);
        if (a->live_alerts && !r->alert[0]) continue;
        view_add(&a->live, type_color(r->type, r->alert[0]), idx, "#%-4ld %s  %-11s %s%s%s", r->id, ts + 11, r->type,
                 r->path, r->alert[0] ? "  [ALERT] " : "", r->alert[0] ? alert_reason(r->alert) : "");
    }
    if (a->live.n == 0) view_add(&a->live, C_DIM, -1, a->live_alerts ? "No alerts yet." : "Waiting for file events... change something in the folder.");
    if (a->follow) a->live.cur = a->live.n - 1;
    view_draw(&a->live, top + 1, 1, h - 2, lw - 2, 1);

    Row sel = {0};
    int have = 0;
    if (a->live.n && a->live.l[a->live.cur].id >= 0) { sel = ring[a->live.l[a->live.cur].id]; have = 1; }

    if (sw) {
        int x = lw;
        box_title(top, x, h, sw, "Statistics");
        mvprintw(top + 1, x + 2, "Events   %ld", total_events);
        attron(COLOR_PAIR(total_alerts ? C_ALERT : C_OK) | A_BOLD);
        mvprintw(top + 2, x + 2, "Alerts   %ld", total_alerts);
        attroff(COLOR_PAIR(total_alerts ? C_ALERT : C_OK) | A_BOLD);
        long mx_c = 1;
        for (int i = 0; i < NTYPES - 1; i++) if (type_count[i] > mx_c) mx_c = type_count[i];
        for (int i = 0; i < NTYPES - 1; i++) {
            int bar = (int)(type_count[i] * 12 / mx_c);
            mvprintw(top + 4 + i, x + 2, "%-11s", TYPES[i]);
            attron(COLOR_PAIR(C_BAR));
            mvhline(top + 4 + i, x + 14, ' ', bar);
            attroff(COLOR_PAIR(C_BAR));
            mvprintw(top + 4 + i, x + 14 + 13, "%ld", type_count[i]);
        }
        int y = top + 5 + (NTYPES - 1), maxy = top + h - 1; /* bottom border row */
        if (y + 7 < maxy) {
            mvprintw(y, x + 2, "Activity, last %d s", SPARK);
            time_t now = time(NULL);
            int vals[SPARK], vmax = 1;
            for (int i = 0; i < SPARK; i++) {
                time_t t = now - (SPARK - 1) + i;
                int b = (int)(t % SPARK);
                vals[i] = spark_stamp[b] == t ? spark_cnt[b] : 0;
                if (vals[i] > vmax) vmax = vals[i];
            }
            for (int row = 0; row < 5; row++)
                for (int i = 0; i < SPARK; i++) {
                    int hgt = vals[i] ? 1 + (vals[i] * 4) / vmax : 0;
                    if (hgt >= 5 - row) {
                        attron(COLOR_PAIR(C_BAR));
                        mvaddch(y + 1 + row, x + 2 + i, ' ');
                        attroff(COLOR_PAIR(C_BAR));
                    }
                }
            mvprintw(y + 6, x + 2, "peak %d events/s", vmax);
            y += 8;
        }
        if (y + 6 < maxy) {
            mvprintw(y, x + 2, "Most active files");
            char names[5][PATH_MAX];
            int cnts[5] = {0}, nn = 0;
            for (int i = r_count > 300 ? r_count - 300 : 0; i < r_count; i++) {
                Row *r = &ring[(r_start + i) % RING];
                int k;
                for (k = 0; k < nn; k++) if (!strcmp(names[k], r->path)) break;
                if (k == nn) {
                    /* keep a larger pool than shown by replacing the weakest slot */
                    if (nn < 5) { snprintf(names[nn], PATH_MAX, "%s", r->path); cnts[nn++] = 0; }
                    else {
                        int w = 0;
                        for (int q = 1; q < 5; q++) if (cnts[q] < cnts[w]) w = q;
                        if (cnts[w] > 1) continue;
                        snprintf(names[w], PATH_MAX, "%s", r->path); cnts[w] = 0; k = w;
                    }
                }
                cnts[k]++;
            }
            for (int i = 0; i < nn; i++)
                for (int j = i + 1; j < nn; j++)
                    if (cnts[j] > cnts[i]) {
                        int t = cnts[i]; cnts[i] = cnts[j]; cnts[j] = t;
                        char tmp[PATH_MAX]; memcpy(tmp, names[i], PATH_MAX); memcpy(names[i], names[j], PATH_MAX); memcpy(names[j], tmp, PATH_MAX);
                    }
            for (int i = 0; i < nn && y + 1 + i < maxy; i++) mvprintw(y + 1 + i, x + 2, "%3dx %.*s", cnts[i], sw - 10, names[i]);
            y += 7;
        }
        if (y + 1 < maxy) mvprintw(y, x + 2, "Protected: %.*s", sw - 15, a->protect && *a->protect ? a->protect : "(none)");
        if (y + 2 < maxy) mvprintw(y + 1, x + 2, "Follow: %s", a->follow ? "ON" : "OFF");
    }
    pthread_mutex_unlock(&mx);

    if (have) {
        char ts[32];
        fmt_time(sel.when, ts, sizeof ts);
        attron(COLOR_PAIR(C_DIM));
        mvhline(rows - 3, 0, ' ', cols);
        attroff(COLOR_PAIR(C_DIM));
        mvprintw(rows - 3, 1, "Selected: #%ld  %s  %s  %.*s%s%s", sel.id, ts, sel.type, cols - 50, sel.path,
                 sel.alert[0] ? "  alert: " : "", sel.alert[0] ? alert_reason(sel.alert) : "");
    }
}

static void draw_integrity(App *a, int rows, int cols) {
    int color = a->integ_diffs == 0 ? C_OK : a->integ_diffs < 0 ? C_WARN : C_ALERT;
    attron(COLOR_PAIR(color) | A_BOLD);
    mvprintw(3, 2, "%.*s", cols - 4, a->integ_status);
    attroff(COLOR_PAIR(color) | A_BOLD);
    box_title(4, 0, rows - 6, cols, "Differences from baseline");
    view_draw(&a->integ, 5, 1, rows - 8, cols - 2, 1);
    if (a->integ.n == 0 && a->integ_diffs == 0) {
        attron(COLOR_PAIR(C_OK));
        mvprintw(6, 3, "Everything matches the baseline.");
        attroff(COLOR_PAIR(C_OK));
    }
}

static void draw_time_machine(App *a, int rows, int cols) {
    int sh = a->snap_n + 3 > 9 ? 9 : a->snap_n + 3;
    if (sh < 4) sh = 4;
    box_title(3, 0, sh, cols, "Snapshots");
    view_draw(&a->snaps, 4, 1, sh - 2, cols - 2, a->tab == 3 && a->follow == 0);
    int dy = 3 + sh;
    box_title(dy, 0, rows - dy - 1, cols, "Comparison (A -> B)");
    view_draw(&a->diff, dy + 1, 1, rows - dy - 3, cols - 2, a->follow == 1);
}

static void draw_files(App *a, int rows, int cols) {
    int changed = 0, gone = 0;
    for (int i = 0; i < a->fi_n; i++) {
        if (a->fi[i].status != '=') changed++;
        if (a->fi[i].status == '-') gone++;
    }
    attron(COLOR_PAIR(C_INFO));
    mvprintw(3, 2, "%d files   %d changed   %s   %s", a->fi_n - gone, changed,
             a->files_have_base ? "compared with baseline" : "no baseline yet (press b)",
             a->files_changed_only ? "[showing changed only]" : "");
    attroff(COLOR_PAIR(C_INFO));
    int dh = 6;
    box_title(4, 0, rows - 6 - dh, cols, "File tree (status vs baseline)");
    view_draw(&a->files, 5, 1, rows - 8 - dh, cols - 2, 1);
    int y = rows - 2 - dh;
    box_title(y, 0, dh + 1, cols, "Selected file");
    if (a->files.n && a->files.l[a->files.cur].id >= 0) {
        FInfo *f = &a->fi[a->files.l[a->files.cur].id];
        char ts[32] = "-";
        if (f->mt) fmt_time(f->mt, ts, sizeof ts);
        mvprintw(y + 1, 2, "Path:      %.*s%s", cols - 20, f->path, f->kind == 'l' ? "  (symlink)" : "");
        mvprintw(y + 2, 2, "Baseline:  %s   %lld bytes   mode %o", f->hb[0] ? f->hb : "(none)", f->sb, f->mb);
        mvprintw(y + 3, 2, "Now:       %s   %lld bytes   mode %o", f->hn[0] ? f->hn : "(none)", f->sn, f->mn);
        mvprintw(y + 4, 2, "Modified:  %s", ts);
        const char *v = f->status == '=' ? "unchanged" : f->status == '+' ? "new file" : f->status == '-' ? "deleted since baseline"
                      : f->status == '~' ? "content changed (hash differs)"
                      : f->status == '?' ? "not verified (file could not be read)" : "permissions changed";
        attron(COLOR_PAIR(f->status == '=' ? C_OK : C_WARN) | A_BOLD);
        mvprintw(y + 5, 2, "Verdict:   %s", v);
        attroff(COLOR_PAIR(f->status == '=' ? C_OK : C_WARN) | A_BOLD);
    } else {
        mvprintw(y + 1, 2, "Select a file to see its fingerprints.");
    }
}

static void draw_history(App *a, int rows, int cols) {
    attron(COLOR_PAIR(C_INFO));
    mvprintw(3, 2, "Filter: file=\"%s\"  type=%s  alerts only=%s   (%d events)", a->hist_file,
             TYPES[a->hist_type], a->hist_alerts ? "yes" : "no", a->hist.n);
    attroff(COLOR_PAIR(C_INFO));
    box_title(4, 0, rows - 6, cols, "Recorded events");
    if (a->hist.n == 0) {
        attron(COLOR_PAIR(C_DIM));
        mvprintw(5, 3, "No matching events.");
        attroff(COLOR_PAIR(C_DIM));
    }
    view_draw(&a->hist, 5, 1, rows - 8, cols - 2, 1);
}

static void show_replay(App *a) {
    if (a->hist.n == 0) return;
    long id = a->hist.l[a->hist.cur].id;
    char *buf = NULL;
    size_t len = 0;
    FILE *m = open_memstream(&buf, &len);
    replay_show(id, 30, m);
    fclose(m);
    popup("Incident replay (+/- 30 s)", buf ? buf : "");
    free(buf);
}

/* ---------- help screen ---------- */
/* key == NULL: section title; key == "": blank separator line */
typedef struct { const char *key, *desc; } HelpRow;
static const HelpRow HELP_ROWS[] = {
    { NULL, "Everywhere" },
    { "1-5", "go to tab 1-5" },
    { "Left Right", "previous / next tab" },
    { "Tab", "next tab (see 4)" },
    { "b", "save baseline snapshot" },
    { "?  q", "this help  /  quit" },
    { "", "" },
    { NULL, "Lists (every tab)" },
    { "Up Down j k", "move the selection" },
    { "PgUp PgDn", "page up / down" },
    { "Home  g", "first line" },
    { "End  G", "last line" },
    { "", "" },
    { NULL, "1 Live" },
    { "f", "follow newest events" },
    { "a", "alerts only on / off" },
    { "Enter", "event details" },
    { "c", "check now (Integrity)" },
    { "r", "write report file" },
    { "s", "take a snapshot" },
    { "", "" },
    { NULL, "2 Integrity" },
    { "c", "re-check vs baseline" },
    { "r", "write report file" },
    { "", "" },
    { NULL, "3 Files" },
    { "c", "changed files only" },
    { "r", "rescan the folder" },
    { "Enter", "file fingerprints" },
    { "", "" },
    { NULL, "4 Time Machine" },
    { "Space", "mark A, then B" },
    { "x", "clear marks" },
    { "s", "take a snapshot" },
    { "Tab", "list <-> comparison" },
    { "", "" },
    { NULL, "5 History" },
    { "/", "search by file name" },
    { "t", "cycle event type" },
    { "a", "alerts only on / off" },
    { "l", "reload the log" },
    { "Enter", "incident replay (30 s)" },
};
#define NHELP ((int)(sizeof HELP_ROWS / sizeof HELP_ROWS[0]))
#define HELP_KEYW 12 /* key column: keys up to 11 characters; descriptions at most 22 */

static void help_row(int y, int x, int w, const HelpRow *r) {
    if (w <= 0) return;
    if (!r->key) { /* section title, same cyan as the directory lines in Files */
        attron(COLOR_PAIR(C_INFO) | A_BOLD);
        mvaddnstr(y, x, r->desc, w);
        attroff(COLOR_PAIR(C_INFO) | A_BOLD);
        return;
    }
    attron(A_BOLD);
    mvprintw(y, x + 1, "%-*.*s", HELP_KEYW, w - 1 < HELP_KEYW ? (w > 1 ? w - 1 : 0) : HELP_KEYW, r->key);
    attroff(A_BOLD);
    if (w > HELP_KEYW + 2) mvaddnstr(y, x + HELP_KEYW + 2, r->desc, w - HELP_KEYW - 2); /* 1 + key + 1 */
}

/* Two columns when the whole list fits (80x24 and larger), otherwise one
 * scrolling column. Esc, q, ? or Enter closes it. */
static void show_help(void) {
    int top = 0;
    for (;;) {
        int rows, cols;
        getmaxyx(stdscr, rows, cols);
        erase();
        int h = rows - 3; /* box from row 0 to rows-2, footer on rows-1 */
        box_title(0, 0, rows - 1, cols, "Help - keyboard shortcuts");
        int split = 0, best = NHELP;
        if (cols >= 78) /* break before a section title so both halves fit */
            for (int i = 1; i < NHELP; i++) {
                if (HELP_ROWS[i].key) continue;
                int left = HELP_ROWS[i - 1].key && !*HELP_ROWS[i - 1].key ? i - 1 : i;
                int m = left > NHELP - i ? left : NHELP - i;
                if (m <= h && m < best) { best = m; split = i; }
            }
        int more_up = 0, more_down = 0;
        if (split) {
            int cw = (cols - 4) / 2;
            for (int i = 0; i < split; i++) help_row(1 + i, 2, cw - 1, &HELP_ROWS[i]);
            attron(COLOR_PAIR(C_DIM));
            mvvline(1, 2 + cw, ACS_VLINE, h);
            attroff(COLOR_PAIR(C_DIM));
            for (int i = split; i < NHELP; i++) help_row(1 + i - split, 4 + cw, cols - 6 - cw, &HELP_ROWS[i]);
            top = 0;
        } else {
            if (top > NHELP - h) top = NHELP - h;
            if (top < 0) top = 0;
            for (int i = 0; i < h && top + i < NHELP; i++) help_row(1 + i, 2, cols - 4, &HELP_ROWS[top + i]);
            more_up = top > 0;
            more_down = top + h < NHELP;
        }
        attron(COLOR_PAIR(C_TITLE));
        mvhline(rows - 1, 0, ' ', cols);
        mvaddnstr(rows - 1, 0, more_up || more_down ? " Up/Down PgUp/PgDn scroll   Esc, q or ? close "
                                                    : " FileDNA - ELEC462 Team 11      Esc, q or ? close ", cols);
        attroff(COLOR_PAIR(C_TITLE));
        if (more_up || more_down) {
            attron(COLOR_PAIR(C_WARN) | A_BOLD);
            mvaddstr(rows - 1, cols - 9 > 0 ? cols - 9 : 0, more_down ? " more v " : " more ^ ");
            attroff(COLOR_PAIR(C_WARN) | A_BOLD);
        }
        refresh();
        int ch = getch();
        if (ch == 27 || ch == 'q' || ch == '?' || ch == '\n') break;
        if (ch == KEY_UP || ch == 'k') top--;
        else if (ch == KEY_DOWN || ch == 'j') top++;
        else if (ch == KEY_PPAGE) top -= h;
        else if (ch == KEY_NPAGE) top += h;
        else if (ch == KEY_HOME || ch == 'g') top = 0;
        else if (ch == KEY_END || ch == 'G') top = NHELP;
    }
}

int tui_run(const char *root, const char *protect_csv, int burst_n, int burst_secs) {
    char abs[PATH_MAX];
    if (!realpath(root, abs)) { perror(root); return 1; }
    struct stat st;
    if (stat(abs, &st) < 0 || !S_ISDIR(st.st_mode)) { fprintf(stderr, "%s: Not a directory\n", root); return 1; }
    /* without a terminal getch() never returns a key, so 'q' could never quit */
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "tui needs an interactive terminal (use 'watch' for plain output)\n");
        return 1;
    }
    Args args = { abs, protect_csv, burst_n, burst_secs, 0 };
    pthread_t th;
    initscr();
    capture_stderr(); /* after initscr: its own fatal errors still reach the terminal */
    cbreak(); noecho(); keypad(stdscr, TRUE); curs_set(0);
    timeout(150);
    if (has_colors()) {
        start_color(); use_default_colors();
        init_pair(C_ALERT, COLOR_RED, -1);
        init_pair(C_OK, COLOR_GREEN, -1);
        init_pair(C_WARN, COLOR_YELLOW, -1);
        init_pair(C_INFO, COLOR_CYAN, -1);
        init_pair(C_BAR, COLOR_BLACK, COLOR_CYAN);
        init_pair(C_DIM, COLOR_BLUE, -1);
        init_pair(C_TITLE, COLOR_WHITE, COLOR_BLUE);
    }
    App a = {0};
    a.root = abs; a.protect = protect_csv; a.follow = 1;
    a.mark_a = a.mark_b = -1;
    a.hist_type = NTYPES - 1;
    pthread_create(&th, NULL, watcher, &args);
    refresh_integrity(&a); refresh_snaps(&a); refresh_diff(&a); refresh_history(&a);

    while (!atomic_load(&watcher_done)) {
        if (a.msg[0] && time(NULL) > a.msg_until) a.msg[0] = 0;
        drain_stderr(&a);
        int rows, cols;
        getmaxyx(stdscr, rows, cols);
        erase();
        if (rows < 20 || cols < 60) {
            mvprintw(0, 0, "Terminal too small (need 60x20).");
        } else {
            draw_header(&a, cols);
            if (a.tab == 0) draw_live(&a, rows, cols);
            else if (a.tab == 1) draw_integrity(&a, rows, cols);
            else if (a.tab == 2) draw_files(&a, rows, cols);
            else if (a.tab == 3) draw_time_machine(&a, rows, cols);
            else draw_history(&a, rows, cols);
            draw_footer(&a, rows, cols);
        }
        refresh();
        int ch = getch();
        if (ch == ERR || ch == KEY_RESIZE) continue;
        if (ch == 'q' || ch == 'Q') break;
        if (ch >= '1' && ch <= '5') { a.tab = ch - '1'; goto tabchanged; }
        if (ch == '\t' && a.tab != 3) { a.tab = (a.tab + 1) % NTABS; goto tabchanged; }
        if (ch == KEY_RIGHT) { a.tab = (a.tab + 1) % NTABS; goto tabchanged; }
        if (ch == KEY_LEFT) { a.tab = (a.tab + NTABS - 1) % NTABS; goto tabchanged; }
        if (ch == '?') { show_help(); continue; }
        if (ch == 'b') { do_baseline(&a); refresh_diff(&a); refresh_files(&a); continue; }
        goto handle;
tabchanged:
        clearok(stdscr, TRUE);
        if (a.tab == 1) refresh_integrity(&a);
        else if (a.tab == 2) refresh_files(&a);
        else if (a.tab == 3) { a.follow = 0; refresh_snaps(&a); refresh_diff(&a); }
        else if (a.tab == 4) refresh_history(&a);
        else a.follow = 1;
        continue;
handle:
        {
            int h = rows - 8;
            if (a.tab == 0) {
                if (ch == 'f') a.follow = 1;
                else if (ch == 'a') { a.live_alerts = !a.live_alerts; a.follow = 1; notify(&a, "Live view: %s", a.live_alerts ? "alerts only" : "all events"); }
                else if (ch == 'c') { a.tab = 1; clearok(stdscr, TRUE); refresh_integrity(&a); notify(&a, "Checked against baseline"); }
                else if (ch == 'r') {
                    int d = report_write(abs, "baseline", "filedna-report.txt");
                    if (d < 0) notify(&a, "Report failed: no baseline yet, press b first");
                    else notify(&a, "Report saved to ./filedna-report.txt (%d difference(s))", d);
                }
                else if (ch == 's') { do_snapshot(&a); }
                else if (view_key(&a.live, ch, h)) a.follow = 0;
                else if (ch == '\n' && a.live.n && a.live.l[a.live.cur].id >= 0) {
                    Row r = ring[a.live.l[a.live.cur].id];
                    char ts[32], info[5000];
                    fmt_time(r.when, ts, sizeof ts);
                    snprintf(info, sizeof info, "Event #%ld\n\nTime:  %s\nType:  %s\nFile:  %s\nAlert: %s\n", r.id, ts,
                             r.type, r.path, r.alert[0] ? alert_reason(r.alert) : "none");
                    popup("Event details", info);
                }
            } else if (a.tab == 1) {
                if (ch == 'c') { refresh_integrity(&a); notify(&a, "Re-checked"); }
                else if (ch == 'r') {
                    int d = report_write(abs, "baseline", "filedna-report.txt");
                    if (d < 0) notify(&a, "Report failed: no baseline yet, press b first");
                    else notify(&a, "Report saved to ./filedna-report.txt (%d difference(s))", d);
                } else view_key(&a.integ, ch, h);
            } else if (a.tab == 2) {
                if (ch == 'c') { a.files_changed_only = !a.files_changed_only; refresh_files(&a); }
                else if (ch == 'r') { refresh_files(&a); notify(&a, "Rescanned"); }
                else if (ch == '\n' && a.files.n && a.files.l[a.files.cur].id >= 0) {
                    FInfo *f = &a.fi[a.files.l[a.files.cur].id];
                    char info[PATH_MAX + 600];
                    snprintf(info, sizeof info, "%s\n\nStatus:    %c\nBaseline:  %s\nNow:       %s\nSize:      %lld -> %lld bytes\nMode:      %o -> %o\n",
                             f->path, f->status, f->hb[0] ? f->hb : "-", f->hn[0] ? f->hn : "-", f->sb, f->sn, f->mb, f->mn);
                    popup("File details", info);
                } else view_key(&a.files, ch, h);
            } else if (a.tab == 3) {
                if (ch == '\t') a.follow = !a.follow;
                else if (ch == 's') { do_snapshot(&a); refresh_diff(&a); }
                else if (ch == 'x') { a.mark_a = a.mark_b = -1; refresh_snaps(&a); refresh_diff(&a); }
                else if (ch == ' ' && a.snap_n && !a.follow) {
                    int i = a.snaps.cur;
                    if (a.mark_a < 0 || (a.mark_a >= 0 && a.mark_b >= 0)) { a.mark_a = i; a.mark_b = -1; }
                    else if (i != a.mark_a) a.mark_b = i;
                    refresh_snaps(&a); refresh_diff(&a);
                } else view_key(a.follow ? &a.diff : &a.snaps, ch, h);
            } else {
                if (ch == '/') {
                    prompt("Search file name:", a.hist_file, sizeof a.hist_file);
                    refresh_history(&a);
                } else if (ch == 't') { a.hist_type = (a.hist_type + 1) % NTYPES; refresh_history(&a); }
                else if (ch == 'a') { a.hist_alerts = !a.hist_alerts; refresh_history(&a); notify(&a, "Alerts only: %s", a.hist_alerts ? "ON" : "OFF"); }
                else if (ch == 'l') { refresh_history(&a); notify(&a, "History reloaded"); }
                else if (ch == '\n') show_replay(&a);
                else view_key(&a.hist, ch, h);
            }
        }
    }
    watch_stop();
    pthread_join(th, NULL);
    drain_stderr(NULL);
    endwin();
    restore_stderr();
    View *views[] = { &a.live, &a.integ, &a.snaps, &a.diff, &a.hist, &a.files };
    for (size_t i = 0; i < sizeof views / sizeof views[0]; i++) free(views[i]->l);
    free(a.fi);
    if (args.rc != 0) { /* the watcher could not run: say why, now that the screen is gone */
        fprintf(stderr, "watcher failed%s%s\n", last_err[0] ? ": " : "", last_err);
        return 1;
    }
    return 0; /* 'q', or Ctrl+C (the watcher's SIGINT handler stops it cleanly) */
}
