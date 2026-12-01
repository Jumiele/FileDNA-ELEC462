#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <fnmatch.h>
#include <unistd.h>
#include <dirent.h>
#include <limits.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include "filedna.h"

#define QCAP 1024
#define MASK (IN_CREATE | IN_MODIFY | IN_CLOSE_WRITE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB | IN_DELETE_SELF)
#define LOG_HEADER "#filedna-log 2"

typedef struct {
    time_t when;
    char type[16];
    char path[PATH_MAX];
    char alert[16]; /* set by the producer ("GAP", "MOVED_OUT"); "" = apply the rules */
} Ev;

static Ev queue[QCAP];
static int q_head, q_tail, q_count;
static pthread_mutex_t q_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t q_not_empty = PTHREAD_COND_INITIALIZER;
static pthread_cond_t q_not_full = PTHREAD_COND_INITIALIZER;
static int g_done; /* producer finished, guarded by q_mx */

/* Shutdown request. Written by the signal handler or by watch_stop() from
 * another thread, read by the producer: a lock-free C11 atomic is both
 * async-signal-safe and free of data races. The handler also writes one byte
 * to a self-pipe so the producer's poll() wakes up at once. */
static atomic_int g_stop;
/* Created once and kept open for the life of the process, so a late
 * watch_stop() or signal can never write to a closed (or reused) descriptor. */
static atomic_int wake_wr = -1;
static int wake_rd = -1;

/* Directory watches. Only the thread that starts watching (before the
 * threads exist) and then the producer thread touch this table. */
typedef struct { int wd; char *rel; unsigned gen; } Watch;
static Watch *watches;
static size_t n_watch, cap_watch;
static unsigned g_gen;
static int ifd = -1;
static char g_root[PATH_MAX];
static struct stat g_data_st; /* data directory: never watched (no self-generated events) */

/* Files whose current write session was already reported. The kernel sends
 * IN_MODIFY for every write() (one 8 MB copy gave ~400 events, each a protected-
 * file alert, plus a false burst alert); only the first write after an open is
 * reported, IN_CLOSE_WRITE ends the session. Keyed by watch descriptor + name,
 * so the entry stays valid when a parent directory is renamed. Producer only. */
typedef struct { int wd; char *name; } Writing;
static Writing *writing;
static size_t n_writing, cap_writing;

/* A directory MOVED_FROM waiting for the MOVED_TO with the same cookie. */
static struct { int active; uint32_t cookie; char rel[PATH_MAX]; } pend;

static void request_stop(void) {
    atomic_store(&g_stop, 1);
    int saved = errno;
    int fd = atomic_load(&wake_wr);
    if (fd >= 0) {
        ssize_t r = write(fd, "x", 1); /* async-signal-safe; non-blocking, a full pipe is fine */
        (void)r;
    }
    errno = saved;
}

static void on_signal(int sig) { (void)sig; request_stop(); }

void watch_stop(void) { request_stop(); }

static void q_push(const char *type, const char *path, const char *alert) {
    pthread_mutex_lock(&q_mx);
    while (q_count == QCAP && !atomic_load(&g_stop)) pthread_cond_wait(&q_not_full, &q_mx);
    if (q_count < QCAP) {
        Ev *e = &queue[q_tail];
        e->when = time(NULL);
        snprintf(e->type, sizeof e->type, "%s", type);
        snprintf(e->path, sizeof e->path, "%s", path);
        snprintf(e->alert, sizeof e->alert, "%s", alert);
        q_tail = (q_tail + 1) % QCAP;
        q_count++;
        pthread_cond_signal(&q_not_empty);
    }
    pthread_mutex_unlock(&q_mx);
}

/* ---------- open write sessions ---------- */

static long writing_find(int wd, const char *name) {
    for (size_t i = 0; i < n_writing; i++)
        if (writing[i].wd == wd && !strcmp(writing[i].name, name)) return (long)i;
    return -1;
}

static void writing_drop(size_t i) {
    free(writing[i].name);
    writing[i] = writing[--n_writing];
}

/* wd < 0: forget every session (events were lost, so report the next write). */
static void writing_forget(int wd) {
    for (size_t i = 0; i < n_writing;) {
        if (wd < 0 || writing[i].wd == wd) writing_drop(i);
        else i++;
    }
}

/* 1 if this IN_MODIFY starts a new write session (report it), 0 if folded. */
static int writing_begin(int wd, const char *name) {
    if (writing_find(wd, name) >= 0) return 0;
    if (n_writing == cap_writing) {
        cap_writing = cap_writing ? cap_writing * 2 : 16;
        writing = realloc(writing, cap_writing * sizeof *writing);
        if (!writing) die("realloc");
    }
    writing[n_writing].wd = wd;
    writing[n_writing].name = xstrdup(name);
    n_writing++;
    return 1;
}

static void writing_end(int wd, const char *name) {
    long i = writing_find(wd, name);
    if (i >= 0) writing_drop((size_t)i);
}

/* ---------- watch table ---------- */

static long watch_find(int wd) {
    for (size_t i = 0; i < n_watch; i++)
        if (watches[i].wd == wd) return (long)i;
    return -1;
}

static const char *rel_of(int wd) {
    long i = watch_find(wd);
    return i < 0 ? NULL : watches[i].rel;
}

/* inotify returns the same wd for a directory that is already watched, so a
 * rescan updates the entry (its path may have changed) instead of adding one. */
static void watch_set(int wd, const char *rel) {
    long i = watch_find(wd);
    if (i >= 0) {
        free(watches[i].rel);
        watches[i].rel = xstrdup(rel);
        watches[i].gen = g_gen;
        return;
    }
    if (n_watch == cap_watch) {
        cap_watch = cap_watch ? cap_watch * 2 : 32;
        watches = realloc(watches, cap_watch * sizeof *watches);
        if (!watches) die("realloc");
    }
    watches[n_watch].wd = wd;
    watches[n_watch].rel = xstrdup(rel);
    watches[n_watch].gen = g_gen;
    n_watch++;
}

static void watch_drop(size_t i) {
    free(watches[i].rel);
    watches[i] = watches[--n_watch];
}

/* 1 if rel is dir itself or lies below it */
static int under(const char *rel, const char *dir) {
    size_t l = strlen(dir);
    return !strncmp(rel, dir, l) && (rel[l] == 0 || rel[l] == '/');
}

/* A directory was renamed inside the tree: the kernel watches follow the
 * inodes, only our relative paths for it and its subdirectories change. */
static void rename_subtree(const char *from, const char *to) {
    size_t lf = strlen(from);
    for (size_t i = 0; i < n_watch;) {
        if (!under(watches[i].rel, from)) { i++; continue; }
        char nr[PATH_MAX];
        const char *rest = watches[i].rel + lf; /* "" or "/sub..." */
        if (strlen(to) + strlen(rest) + 1 > sizeof nr) {
            inotify_rm_watch(ifd, watches[i].wd);
            watch_drop(i);
            continue;
        }
        strcpy(nr, to);
        strcat(nr, rest);
        free(watches[i].rel);
        watches[i].rel = xstrdup(nr);
        i++;
    }
}

/* A directory left the tree (moved elsewhere): stop watching it. */
static void remove_subtree(const char *rel) {
    for (size_t i = 0; i < n_watch;) {
        if (under(watches[i].rel, rel)) {
            inotify_rm_watch(ifd, watches[i].wd);
            watch_drop(i);
        } else {
            i++;
        }
    }
}

static int is_data_dir(const struct stat *st) {
    return st->st_dev == g_data_st.st_dev && st->st_ino == g_data_st.st_ino;
}

static void add_watch_tree(const char *rel) {
    char full[PATH_MAX];
    if (path_join(full, sizeof full, g_root, rel) < 0) {
        fprintf(stderr, "not watching %s/%s: path too long\n", g_root, rel);
        return;
    }
    int wd = inotify_add_watch(ifd, full, MASK);
    if (wd < 0) { perror(full); return; }
    watch_set(wd, rel);
    DIR *d = opendir(full);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") || !strcmp(de->d_name, ".filedna")) continue;
        char r[PATH_MAX], f2[PATH_MAX];
        if ((*rel ? path_join(r, sizeof r, rel, de->d_name) : path_join(r, sizeof r, de->d_name, "")) < 0 ||
            path_join(f2, sizeof f2, g_root, r) < 0) {
            fprintf(stderr, "not watching %s/%s/%s: path too long\n", g_root, rel, de->d_name);
            continue;
        }
        struct stat st;
        if (lstat(f2, &st) == 0 && S_ISDIR(st.st_mode) && !is_data_dir(&st)) add_watch_tree(r);
    }
    closedir(d);
}

/* After IN_Q_OVERFLOW the kernel dropped events, so directories may have been
 * created, renamed or deleted without us knowing. Walk the tree again: every
 * directory found is (re)watched with its current path; entries not seen in
 * this pass belong to directories that are gone and are removed. */
static size_t rescan_watches(void) {
    g_gen++;
    add_watch_tree("");
    for (size_t i = 0; i < n_watch;) {
        if (watches[i].gen != g_gen) {
            inotify_rm_watch(ifd, watches[i].wd);
            watch_drop(i);
        } else {
            i++;
        }
    }
    return n_watch;
}

/* Directory events are logged with a trailing '/' so they read differently
 * from file events. */
static void q_push_dir(const char *type, const char *rel, const char *alert) {
    char p[PATH_MAX + 1];
    snprintf(p, sizeof p, "%s/", rel);
    q_push(type, p, alert);
}

/* The pending MOVED_FROM got no partner: the directory left the tree. Its
 * files vanish without any per-file event, so this is an alert. */
static void flush_pending_move(void) {
    if (!pend.active) return;
    q_push_dir("RENAME_FROM", pend.rel, "MOVED_OUT");
    remove_subtree(pend.rel);
    pend.active = 0;
}

static void handle_event(const struct inotify_event *ev) {
    if (ev->mask & IN_Q_OVERFLOW) {
        flush_pending_move();
        writing_forget(-1);
        size_t n = rescan_watches();
        char msg[128];
        snprintf(msg, sizeof msg, "(kernel event queue overflow: events lost, %zu directories rescanned)", n);
        q_push("OVERFLOW", msg, "GAP");
        return;
    }
    if (ev->mask & IN_IGNORED) { /* watch removed: directory deleted or unwatched */
        long i = watch_find(ev->wd);
        if (i >= 0) watch_drop((size_t)i);
        writing_forget(ev->wd);
        return;
    }
    const char *rel = rel_of(ev->wd);
    if (!rel || !ev->len) return;
    char path[PATH_MAX];
    if ((*rel ? path_join(path, sizeof path, rel, ev->name) : path_join(path, sizeof path, ev->name, "")) < 0)
        return; /* cannot be represented in a PATH_MAX record */

    int matches_pending = pend.active && (ev->mask & IN_MOVED_TO) && ev->cookie == pend.cookie;
    if (pend.active && !matches_pending) flush_pending_move();

    if (ev->mask & IN_ISDIR) {
        if (ev->mask & IN_CREATE) {
            q_push_dir("CREATE", path, "");
            add_watch_tree(path);
        } else if (ev->mask & IN_DELETE) {
            q_push_dir("DELETE", path, ""); /* its files were reported one by one before */
        } else if (ev->mask & IN_MOVED_FROM) { /* reported once we know where it went */
            pend.active = 1;
            pend.cookie = ev->cookie;
            snprintf(pend.rel, sizeof pend.rel, "%s", path);
        } else if (ev->mask & IN_MOVED_TO) {
            if (matches_pending) {
                q_push_dir("RENAME_FROM", pend.rel, "");
                q_push_dir("RENAME_TO", path, "");
                rename_subtree(pend.rel, path);
                pend.active = 0;
            } else { /* moved in from outside the tree */
                q_push_dir("RENAME_TO", path, "");
                add_watch_tree(path);
            }
        }
        return;
    }
    if (ev->mask & IN_CLOSE_WRITE) { writing_end(ev->wd, ev->name); return; }
    if (ev->mask & IN_MODIFY) {
        if (writing_begin(ev->wd, ev->name)) q_push("MODIFY", path, "");
        return;
    }
    /* the name now refers to a different file (or none) */
    if (ev->mask & (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO)) writing_end(ev->wd, ev->name);
    const char *type = NULL;
    if (ev->mask & IN_CREATE) type = "CREATE";
    else if (ev->mask & IN_DELETE) type = "DELETE";
    else if (ev->mask & IN_MOVED_FROM) type = "RENAME_FROM";
    else if (ev->mask & IN_MOVED_TO) type = "RENAME_TO";
    else if (ev->mask & IN_ATTRIB) type = "ATTRIB";
    if (type) q_push(type, path, "");
}

static void *producer(void *arg) {
    (void)arg;
    char buf[16384] __attribute__((aligned(__alignof__(struct inotify_event))));
    struct pollfd pfd[2] = { { .fd = ifd, .events = POLLIN }, { .fd = wake_rd, .events = POLLIN } };
    while (!atomic_load(&g_stop)) {
        int pr = poll(pfd, 2, 500);
        if (pr == 0) { flush_pending_move(); continue; } /* quiet: a lone MOVED_FROM was a move out */
        if (pr < 0) continue;                             /* EINTR from the signal */
        if (pfd[1].revents) break;                        /* woken by request_stop() */
        ssize_t len = read(ifd, buf, sizeof buf);
        if (len <= 0) continue;
        for (char *p = buf; p < buf + len;) {
            const struct inotify_event *ev = (const struct inotify_event *)p;
            p += sizeof *ev + ev->len;
            handle_event(ev);
        }
    }
    pthread_mutex_lock(&q_mx);
    g_done = 1;
    pthread_cond_broadcast(&q_not_empty);
    pthread_mutex_unlock(&q_mx);
    return NULL;
}

typedef struct {
    char *protect; /* comma separated glob list */
    int burst_n, burst_secs;
    EventSink sink;
    void *ud;
} Cfg;

static int is_protected(const char *csv, const char *path) {
    if (!csv || !*csv) return 0;
    char *copy = xstrdup(csv), *save, *tok;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    int hit = 0;
    for (tok = strtok_r(copy, ",", &save); tok && !hit; tok = strtok_r(NULL, ",", &save)) {
        /* "*.c, *.h": spaces around a pattern would otherwise make it never match */
        while (*tok == ' ') tok++;
        for (size_t n = strlen(tok); n && tok[n - 1] == ' ';) tok[--n] = 0;
        if (*tok && (!fnmatch(tok, base, 0) || !fnmatch(tok, path, 0))) hit = 1;
    }
    free(copy);
    return hit;
}

/* Next event id, and whether the log already switched to format 2.
 * Logs written before format 2 have no header and unescaped paths. */
static long scan_log(int *is_v2) {
    char lp[4096];
    log_path(lp, sizeof lp);
    *is_v2 = 0;
    FILE *f = fopen(lp, "r");
    if (!f) return 1;
    long id = 0, last = 0;
    char line[8192];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#') {
            if (!strncmp(line, LOG_HEADER, strlen(LOG_HEADER))) *is_v2 = 1;
            continue;
        }
        last = atol(line);
        id++;
    }
    fclose(f);
    return (last > id ? last : id) + 1;
}

static void *consumer(void *arg) {
    Cfg *cfg = arg;
    char lp[4096];
    log_path(lp, sizeof lp);
    int is_v2;
    long id = scan_log(&is_v2);
    FILE *lf = fopen(lp, "a");
    if (!lf) die(lp);
    /* New log: header first. Legacy log: the header switches the rest of the
     * file to format 2, the old lines above it stay readable as they are. */
    if (!is_v2) fprintf(lf, "%s\n", LOG_HEADER);
    time_t *recent = calloc((size_t)cfg->burst_n, sizeof *recent);
    if (!recent) die("calloc");
    int rpos = 0;
    time_t last_burst = 0;
    for (;;) {
        pthread_mutex_lock(&q_mx);
        while (q_count == 0 && !g_done) pthread_cond_wait(&q_not_empty, &q_mx);
        if (q_count == 0 && g_done) { pthread_mutex_unlock(&q_mx); break; }
        Ev e = queue[q_head];
        q_head = (q_head + 1) % QCAP;
        q_count--;
        pthread_cond_signal(&q_not_full);
        pthread_mutex_unlock(&q_mx);

        int gap = !strcmp(e.alert, "GAP");
        char alert[64] = "-";
        if (e.alert[0]) snprintf(alert, sizeof alert, "%s", e.alert);
        else if (is_protected(cfg->protect, e.path)) snprintf(alert, sizeof alert, "PROTECTED");
        recent[rpos] = e.when;
        rpos = (rpos + 1) % cfg->burst_n;
        time_t oldest = recent[rpos];
        int burst = !gap && oldest && (e.when - oldest) < cfg->burst_secs && e.when != last_burst;
        char ts[32];
        fmt_time(e.when, ts, sizeof ts);
        fprintf(lf, "%ld\t%ld\t%s\t", id, (long)e.when, e.type);
        fput_field(lf, e.path); /* escaped so tabs/newlines in names cannot break the record */
        fprintf(lf, "\t%s\n", alert);
        if (cfg->sink) cfg->sink(id, e.when, e.type, e.path, alert, cfg->ud);
        else if (strcmp(alert, "-")) printf("#%-4ld %s  %-11s %s   [ALERT: %s]\n", id, ts, e.type, e.path, alert_reason(alert));
        else printf("#%-4ld %s  %-11s %s\n", id, ts, e.type, e.path);
        id++;
        if (burst) {
            last_burst = e.when;
            fprintf(lf, "%ld\t%ld\tBURST\t", id, (long)e.when);
            fput_field(lf, e.path);
            fputs("\tBURST\n", lf);
            if (cfg->sink) cfg->sink(id, e.when, "BURST", e.path, "BURST", cfg->ud);
            else printf("#%-4ld %s  %-11s %d events within %d s   [ALERT: burst]\n", id, ts, "BURST",
                        cfg->burst_n, cfg->burst_secs);
            id++;
            memset(recent, 0, (size_t)cfg->burst_n * sizeof *recent);
        }
        fflush(lf);
        fflush(stdout);
    }
    fclose(lf);
    free(recent);
    return NULL;
}

/* g_stop is deliberately NOT reset here: in the TUI, watch_stop() may run
 * (user pressed q) before this thread got this far, and clearing the request
 * would leave the watcher running forever and the UI stuck in pthread_join.
 * A stop requested before the start makes watch_run_ex return at once. */
static void reset_state(void) {
    g_done = 0;
    q_head = q_tail = q_count = 0;
    n_watch = 0;
    g_gen = 0;
    pend.active = 0;
}

int watch_run_ex(const char *root, const char *protect_csv, int burst_n, int burst_secs,
                 EventSink sink, void *ud) {
    reset_state();
    if (!realpath(root, g_root)) { perror(root); return 1; }
    struct stat st;
    if (stat(g_root, &st) < 0 || !S_ISDIR(st.st_mode)) { fprintf(stderr, "%s: Not a directory\n", root); return 1; }
    char dd[4096];
    snprintf(dd, sizeof dd, "%s", data_dir());
    if (ensure_dir(dd) < 0 || stat(dd, &g_data_st) < 0) { perror(dd); return 1; }
    if (is_data_dir(&st)) {
        /* every log write would be reported as an event about the log itself */
        fprintf(stderr, "%s: cannot watch the data directory itself (choose another -d)\n", root);
        return 1;
    }
    if (wake_rd < 0) {
        int p[2];
        if (pipe2(p, O_CLOEXEC | O_NONBLOCK) < 0) { perror("pipe2"); return 1; }
        wake_rd = p[0];
        atomic_store(&wake_wr, p[1]);
    }
    ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd < 0) { perror("inotify_init1"); return 1; }
    add_watch_tree("");
    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    Cfg cfg = { .protect = (char *)protect_csv, .burst_n = burst_n < 2 ? 2 : burst_n, .burst_secs = burst_secs,
                .sink = sink, .ud = ud };
    if (!sink) printf("Watching %s (%zu directories). Press Ctrl+C to stop.\n", g_root, n_watch);
    if (!sink) fflush(stdout);
    pthread_t tp, tc;
    pthread_create(&tp, NULL, producer, NULL);
    pthread_create(&tc, NULL, consumer, &cfg);
    pthread_join(tp, NULL);
    pthread_join(tc, NULL);
    close(ifd);
    ifd = -1;
    for (size_t i = 0; i < n_watch; i++) free(watches[i].rel);
    free(watches);
    writing_forget(-1);
    free(writing);
    writing = NULL;
    cap_writing = 0;
    watches = NULL;
    n_watch = cap_watch = 0;
    if (!sink) printf("\nStopped.\n");
    return 0;
}

int watch_run(const char *root, const char *protect_csv, int burst_n, int burst_secs) {
    return watch_run_ex(root, protect_csv, burst_n, burst_secs, NULL, NULL);
}
