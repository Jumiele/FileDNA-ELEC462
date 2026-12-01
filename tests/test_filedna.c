/*
 * FileDNA automated tests (ELEC462 Team 11).
 *
 *   make test            (same as: build/test_filedna ./filedna)
 *
 * The program under test is started as a child process with fork() + execv(),
 * never through a shell. Its stdout/stderr are redirected (dup2) into files in
 * a private temporary directory made with mkdtemp(), and every run is limited
 * by alarm(): a hung child is killed by SIGALRM and counted as a failure.
 * Everything the tests create lives under that directory, which is removed at
 * the end (set FILEDNA_KEEP=1 to keep it for debugging).
 *
 * Part 1 reproduces the original 24 shell tests one by one, with the same
 * names, data and order. Part 2 adds regression tests (snapshot listing,
 * invalid directories, unusual file names, over-long paths). Part 3 covers
 * runtime reliability and the TUI, part 4 integrity verification and alerts,
 * part 5 directory events and option checking.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define RUN_TIMEOUT 20     /* seconds a single command may take */
#define STOP_TIMEOUT 5     /* seconds a watcher may take to exit after SIGINT */
#define SUITE_TIMEOUT 600  /* whole suite */

static char BIN[PATH_MAX];  /* absolute path of ./filedna */
static char D[PATH_MAX];    /* private temporary directory */
static char DATA[PATH_MAX]; /* data directory passed with -d */
static char *out, *err;     /* captured stdout / stderr of the last run */
static int status;          /* exit code of the last run, -1 if killed */
static int pass, fail, skip;

/* ------------------------------------------------------------------ helpers */

static void check(const char *name, int cond) {
    if (cond) { pass++; printf("PASS  %s\n", name); }
    else      { fail++; printf("FAIL  %s\n", name); }
    fflush(stdout);
}

static void skip_test(const char *name, const char *why) {
    skip++;
    printf("SKIP  %s (%s)\n", name, why);
}

static void section(const char *title) { printf("\n-- %s --\n", title); }

static void rm_at(int dfd, const char *name);

/* Setup step failed (not a test failure): clean up and stop with exit code 2. */
static void fatal(const char *what) {
    perror(what);
    if (D[0] && !getenv("FILEDNA_KEEP") && chdir("/") == 0) rm_at(AT_FDCWD, D);
    exit(2);
}

/* Path inside D. Eight rotating buffers so several can be used in one call. */
static const char *at(const char *fmt, ...) {
    static char buf[8][PATH_MAX];
    static int k;
    char rel[PATH_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(rel, sizeof rel, fmt, ap);
    va_end(ap);
    k = (k + 1) % 8;
    if ((size_t)snprintf(buf[k], sizeof buf[k], "%s/%s", D, rel) >= sizeof buf[k]) {
        fprintf(stderr, "test path too long\n");
        exit(2);
    }
    return buf[k];
}

/* at() buffers are reused, so paths kept across several runs are copied. */
#define PATH_VAR(var, ...) char var[PATH_MAX]; snprintf(var, sizeof var, "%s", at(__VA_ARGS__))

static void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static void write_mode(const char *path, const char *text, int flags) {
    int fd = open(path, O_WRONLY | O_CREAT | flags, 0644);
    if (fd < 0) fatal(path);
    size_t len = strlen(text);
    if (write(fd, text, len) != (ssize_t)len) fatal(path);
    close(fd);
}
static void put(const char *path, const char *text) { write_mode(path, text, O_TRUNC); }
static void append(const char *path, const char *text) { write_mode(path, text, O_APPEND); }

static void mkdir_p(const char *path) {
    if (mkdir(path, 0755) < 0 && errno != EEXIST) fatal(path);
}

static int exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

static char *read_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return calloc(1, 1);
    size_t cap = 4096, n = 0, r;
    char *s = malloc(cap);
    if (!s) fatal("malloc");
    while ((r = fread(s + n, 1, cap - n - 1, f)) > 0) {
        n += r;
        if (cap - n < 2) {
            cap *= 2;
            s = realloc(s, cap);
            if (!s) fatal("realloc");
        }
    }
    s[n] = 0;
    fclose(f);
    return s;
}

static int contains(const char *hay, const char *needle) { return strstr(hay, needle) != NULL; }

static int count_of(const char *hay, const char *needle) {
    int c = 0;
    for (const char *p = hay; (p = strstr(p, needle)); p += strlen(needle)) c++;
    return c;
}

static int count_lines(const char *s) {
    int c = 0;
    for (; *s; s++) if (*s == '\n') c++;
    return c;
}

/* 1 if some single line contains a, then b, then c (in that order). */
static int line_has(const char *text, const char *a, const char *b, const char *c) {
    const char *line = text;
    while (*line) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        char *l = strndup(line, len);
        if (!l) fatal("strndup");
        const char *p = strstr(l, a);
        if (p && b) p = strstr(p + strlen(a), b);
        if (p && c) p = strstr(p + strlen(b), c);
        free(l);
        if (p) return 1;
        if (!end) break;
        line = end + 1;
    }
    return 0;
}

static int last_line_is(const char *text, const char *want) {
    size_t n = strlen(text);
    while (n && text[n - 1] == '\n') n--;
    size_t start = n;
    while (start && text[start - 1] != '\n') start--;
    return n - start == strlen(want) && !strncmp(text + start, want, n - start);
}

/* argv for: BIN -d DATA <args...> */
static char **make_argv(const char *first, va_list ap) {
    static char *argv[64];
    int i = 0;
    argv[i++] = BIN;
    argv[i++] = "-d";
    argv[i++] = DATA;
    for (const char *a = first; a && i < 63; a = va_arg(ap, const char *)) argv[i++] = (char *)a;
    argv[i] = NULL;
    return argv;
}

/* Child side: redirect stdin/stdout/stderr, arm the timeout, exec. */
static void exec_child(char **argv, const char *out_path, const char *err_path, int timeout_s) {
    int fi = open("/dev/null", O_RDONLY);
    int fo = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int fe = open(err_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fi < 0 || fo < 0 || fe < 0) _exit(126);
    dup2(fi, STDIN_FILENO);
    dup2(fo, STDOUT_FILENO);
    dup2(fe, STDERR_FILENO);
    close(fi); close(fo); close(fe);
    alarm((unsigned)timeout_s); /* survives execv: SIGALRM kills a hung program */
    execv(argv[0], argv);
    _exit(127);
}

static int decode(int st) {
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    if (WIFSIGNALED(st))
        printf("      (child killed by signal %d%s)\n", WTERMSIG(st),
               WTERMSIG(st) == SIGALRM ? ": timed out" : "");
    return -1;
}

static int run_with_timeout(int timeout_s, const char *first, ...) {
    va_list ap;
    va_start(ap, first);
    char **argv = make_argv(first, ap);
    va_end(ap);
    const char *op = at(".out"), *ep = at(".err");
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) fatal("fork");
    if (pid == 0) exec_child(argv, op, ep, timeout_s);
    int st;
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR) fatal("waitpid");
    free(out); free(err);
    out = read_file(op);
    err = read_file(ep);
    return status = decode(st);
}

/* Run filedna -d DATA <args> and capture output. */
#define fdna(...) run_with_timeout(RUN_TIMEOUT, __VA_ARGS__, (const char *)NULL)
#define fdna_t(secs, ...) run_with_timeout(secs, __VA_ARGS__, (const char *)NULL)

/* Start a long-running command (watch) in the background. */
static pid_t spawn_bg(const char *out_path, const char *err_path, const char *first, ...) {
    va_list ap;
    va_start(ap, first);
    char **argv = make_argv(first, ap);
    va_end(ap);
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) fatal("fork");
    if (pid == 0) exec_child(argv, out_path, err_path, RUN_TIMEOUT + 10);
    return pid;
}
#define spawn(o, e, ...) spawn_bg(o, e, __VA_ARGS__, (const char *)NULL)

/* Wait (up to timeout_ms) until a file contains needle. Used instead of fixed
 * sleeps: the watcher prints "Watching ..." once its watches are in place, and
 * events are printed in the order the kernel delivered them, so seeing a
 * later marker file proves every earlier event was processed. */
static int wait_for(const char *path, const char *needle, int timeout_ms) {
    for (int waited = 0;; waited += 20) {
        char *s = read_file(path);
        int hit = contains(s, needle);
        free(s);
        if (hit) return 1;
        if (waited >= timeout_ms) {
            printf("      (gave up waiting %d ms for \"%s\")\n", timeout_ms, needle);
            return 0;
        }
        sleep_ms(20);
    }
}

/* Stop a background command with sig, then wait up to STOP_TIMEOUT before SIGKILL. */
static int stop_bg_sig(pid_t pid, int sig) {
    kill(pid, sig);
    int st;
    for (int waited = 0; waited < STOP_TIMEOUT * 1000; waited += 50) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return decode(st);
        if (r < 0 && errno != EINTR) return -1;
        sleep_ms(50);
    }
    printf("      (watcher ignored SIGINT for %d s, killing it)\n", STOP_TIMEOUT);
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    return -1;
}
/* Ctrl+C equivalent */
static int stop_bg(pid_t pid) { return stop_bg_sig(pid, SIGINT); }

/* rm -rf using directory file descriptors (openat/unlinkat), so it also
 * works for trees deeper than PATH_MAX and for directories we chmod'ed 000. */
static void rm_at(int dfd, const char *name) {
    struct stat st;
    if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) < 0) return;
    if (!S_ISDIR(st.st_mode)) { unlinkat(dfd, name, 0); return; }
    if (fchmodat(dfd, name, 0700, 0) < 0) { /* best effort; unlinkat below reports nothing either */ }
    int fd = openat(dfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd >= 0) {
        DIR *d = fdopendir(fd);
        if (!d) { close(fd); return; }
        for (int removed = 1; removed;) {
            removed = 0;
            rewinddir(d);
            struct dirent *de;
            while ((de = readdir(d))) {
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
                rm_at(fd, de->d_name);
                removed++;
            }
        }
        closedir(d);
    }
    unlinkat(dfd, name, AT_REMOVEDIR);
}

static void set_data(const char *name) {
    snprintf(DATA, sizeof DATA, "%s", at("%s", name));
}

/* ------------------------------------------- part 1: original 24 tests */

static void original_suite(void) {
    section("original suite (ported from tests/run_tests.sh)");
    set_data("data");
    PATH_VAR(T, "t");
    mkdir_p(T);
    mkdir_p(at("t/sub"));
    put(at("t/main.c"), "a\n");
    put(at("t/notes.txt"), "b\n");
    put(at("t/sub/data.csv"), "c\n");

    fdna("scan", T);
    check("scan lists 3 files", last_line_is(out, "3 file(s)"));
    /* sha256("a\n") computed independently (sha256sum), first 12 hex digits */
    fdna("scan", T);
    check("scan sha256 is correct", contains(out, "87428fc52280"));
    fdna("snapshot", T);
    check("snapshot saves baseline", status == 0 && exists(at("data/snapshots/baseline.snap")));
    fdna("check", T);
    check("check is OK when unchanged", contains(out, "INTEGRITY: OK"));

    append(at("t/main.c"), "x\n");
    unlink(at("t/sub/data.csv"));
    put(at("t/new.txt"), "n\n");
    chmod(at("t/notes.txt"), 0600);
    fdna("check", T);
    check("check detects modified", contains(out, "MODIFIED  main.c"));
    check("check detects deleted", contains(out, "DELETED   sub/data.csv"));
    check("check detects created", contains(out, "CREATED   new.txt"));
    check("check detects permission change", contains(out, "PERMS     notes.txt"));
    check("check exits 1 when changed", status == 1);

    fdna("snapshot", T, "second");
    fdna("diff", "baseline", "second");
    check("diff shows differences", contains(out, "MODIFIED  main.c"));
    fdna("diff", "second", "second");
    check("diff of same snapshot is empty", contains(out, "no differences"));

    if (symlink("main.c", at("t/link1")) < 0) fatal("symlink");
    fdna("snapshot", T, "withlink");
    fdna("scan", T);
    check("scan marks symlinks", contains(out, "link1  (symlink)"));
    unlink(at("t/link1"));
    if (symlink("notes.txt", at("t/link1")) < 0) fatal("symlink");
    fdna("check", T, "withlink");
    check("check detects symlink retarget", contains(out, "link1  (symlink target changed)"));
    unlink(at("t/link1"));
    fdna("check", T, "withlink");
    check("check detects symlink removal", contains(out, "DELETED   link1"));
    fdna("snapshots");
    check("snapshots lists names", line_has(out, "second", NULL, NULL) && contains(out, "\nsecond\n"));

    PATH_VAR(wout, "watch.out");
    pid_t w = spawn(wout, at("watch.err"), "watch", T, "-p", "*.c", "-b", "3:5");
    wait_for(wout, "Watching", 5000);
    append(at("t/main.c"), "y\n");
    put(at("t/live.txt"), "z\n");
    mkdir_p(at("t/newdir"));
    put(at("t/.sync1"), ""); /* printed => newdir's CREATE was handled and it is watched */
    wait_for(wout, ".sync1", 5000);
    put(at("t/newdir/in.txt"), "q\n");
    unlink(at("t/live.txt"));
    put(at("t/.sync2"), ""); /* printed => all events above were printed */
    wait_for(wout, ".sync2", 5000);
    stop_bg(w);
    char *wo = read_file(wout);
    check("watch sees MODIFY on protected file with alert", line_has(wo, "MODIFY ", "main.c", "ALERT"));
    check("watch sees CREATE", line_has(wo, "CREATE ", "live.txt", NULL));
    check("watch sees DELETE", line_has(wo, "DELETE ", "live.txt", NULL));
    check("watch follows new directories", contains(wo, "newdir/in.txt"));
    check("burst alert raised", contains(wo, "BURST"));
    free(wo);

    fdna("history", "-f", "live");
    check("history filters by file", contains(out, "live.txt"));
    fdna("history", "-t", "DELETE");
    check("history filters by type", count_lines(out) >= 2);
    fdna("replay", "1", "60");
    check("replay works", contains(out, ">>"));
    PATH_VAR(rp, "r.txt");
    fdna("report", T, rp, "baseline");
    char *r = read_file(rp);
    check("report is written", status == 0 && contains(r, "Integrity check"));
    free(r);
}

/* ------------------------------------------- part 2: regression tests */

static void snapshot_listing(void) {
    section("snapshot listing (replaces system(\"ls | sed\"))");
    set_data("data_list");
    PATH_VAR(T, "t");

    fdna("snapshots");
    check("snapshots: none yet gives empty output and exit 0", status == 0 && out[0] == 0);

    fdna("snapshot", T, "zeta");
    fdna("snapshot", T, "alpha");
    fdna("snapshot", T, "mid name");
    fdna("snapshots");
    check("snapshots: sorted, one per line, names with spaces kept",
          status == 0 && !strcmp(out, "alpha\nmid name\nzeta\n"));

    mkdir_p(at("data_list"));
    mkdir_p(at("data_list/snapshots"));
    put(at("data_list/snapshots/notes.txt"), "not a snapshot\n");
    put(at("data_list/snapshots/.hidden.snap"), "#filedna 2\n");
    fdna("snapshots");
    check("snapshots: ignores non-.snap and hidden files", !strcmp(out, "alpha\nmid name\nzeta\n"));

    /* With the old system() call this data directory name ran two commands. */
    set_data("inj'$(touch INJECTED)'`touch INJECTED2`;touch INJECTED3;'");
    fdna("snapshot", T, "s1");
    fdna("snapshots");
    check("snapshots: shell metacharacters in data dir are not executed",
          status == 0 && !strcmp(out, "s1\n") && !exists(at("INJECTED")) && !exists(at("INJECTED2")) &&
          !exists(at("INJECTED3")));

    set_data("data_list");
    fdna("snapshot", T, "../escape");
    check("snapshot: name with '/' is rejected", status == 1 && !exists(at("data_list/escape.snap")));
    fdna("check", T, "../snapshots/alpha");
    check("check: snapshot name with '/' is rejected", status == 1 && contains(err, "invalid snapshot name"));
}

static void invalid_directories(void) {
    section("invalid directories and arguments");
    set_data("data_inv");
    PATH_VAR(T, "t");
    PATH_VAR(missing, "does-not-exist");
    PATH_VAR(file, "t/notes.txt");

    fdna("scan", missing);
    check("scan: missing directory exits 1 with an error", status == 1 && contains(err, "No such file"));
    fdna("scan", file);
    check("scan: regular file is rejected", status == 1 && contains(err, "Not a directory"));
    fdna("snapshot", missing);
    check("snapshot: missing directory saves nothing",
          status == 1 && !exists(at("data_inv/snapshots/baseline.snap")));
    fdna("snapshot", T);
    fdna("check", missing);
    check("check: missing directory exits 1", status == 1);
    fdna("check", T, "nosuch");
    check("check: missing snapshot exits 1", status == 1 && contains(err, "nosuch.snap"));
    fdna("diff", "baseline", "nosuch");
    check("diff: missing snapshot exits 1", status == 1);
    fdna_t(5, "watch", missing);
    check("watch: missing directory exits 1", status == 1);
    fdna_t(5, "watch", file);
    check("watch: regular file is rejected", status == 1 && contains(err, "Not a directory"));
    fdna_t(5, "tui", T);
    check("tui: refuses to start without a terminal", status == 1 && contains(err, "terminal"));
    fdna("report", missing, at("rep.txt"));
    check("report: missing directory exits 1, writes nothing", status == 1 && !exists(at("rep.txt")));
    fdna("replay", "999999");
    check("replay: unknown event id exits 1", status == 1);
    fdna("bogus-command");
    check("unknown command prints usage and exits 1", status == 1 && contains(out, "Usage:"));

    if (geteuid() == 0) {
        skip_test("scan: unreadable subdirectory is skipped", "running as root");
        return;
    }
    PATH_VAR(U, "unread");
    mkdir_p(U);
    mkdir_p(at("unread/locked"));
    put(at("unread/ok.txt"), "ok\n");
    put(at("unread/locked/secret.txt"), "s\n");
    chmod(at("unread/locked"), 0);
    fdna("scan", U);
    check("scan: unreadable subdirectory is skipped, rest is listed",
          status == 0 && contains(out, "ok.txt") && !contains(out, "secret.txt") && contains(err, "skip"));
    chmod(at("unread/locked"), 0755);
}

static void unusual_names(void) {
    section("unusual file names");
    set_data("data_odd");
    PATH_VAR(O, "odd");
    mkdir_p(O);
    static const char *names[] = {
        "with space.txt", "tab\there.txt", "new\nline.txt", "-dash.txt",
        "quote'\"$(x);&|.txt", "back\\slash.txt", "\xc3\xbcnicode-\xc3\xa9.txt", "star*?[x].txt",
    };
    const int N = (int)(sizeof names / sizeof names[0]);
    for (int i = 0; i < N; i++) put(at("odd/%s", names[i]), "v1\n");

    fdna("scan", O);
    check("scan lists all 8 unusual names", status == 0 && last_line_is(out, "8 file(s)"));
    fdna("snapshot", O);
    char *snap = read_file(at("data_odd/snapshots/baseline.snap"));
    check("snapshot stores tab/newline/backslash escaped, one record per line",
          count_lines(snap) == 3 + N && contains(snap, "tab\\there.txt") && contains(snap, "new\\nline.txt") &&
              contains(snap, "back\\\\slash.txt"));
    free(snap);
    fdna("check", O);
    check("check: unusual names round-trip (INTEGRITY: OK)", status == 0 && contains(out, "INTEGRITY: OK"));

    append(at("odd/tab\there.txt"), "v2\n");
    fdna("check", O);
    check("check: only the modified unusual name is reported",
          status == 1 && contains(out, "MODIFIED  tab\there.txt") && count_of(out, "MODIFIED") == 1 &&
              !contains(out, "DELETED") && !contains(out, "CREATED"));
    fdna("snapshot", O, "after");
    fdna("diff", "baseline", "after");
    check("diff: unusual name shown as modified", contains(out, "MODIFIED  tab\there.txt") &&
                                                      count_of(out, "MODIFIED") == 1);

    pid_t w = spawn(at("odd.out"), at("odd.err"), "watch", O);
    wait_for(at("odd.out"), "Watching", 5000);
    append(at("odd/new\nline.txt"), "v2\n");
    append(at("odd/quote'\"$(x);&|.txt"), "v2\n");
    put(at("odd/zz-sync"), "");
    wait_for(at("odd.out"), "zz-sync", 5000);
    check("watch with unusual names stops cleanly on SIGINT", stop_bg(w) == 0);
    fdna("history", "-f", "line.txt");
    check("history: path with newline survives the event log", contains(out, "new\nline.txt"));
    fdna("history", "-f", "$(x)");
    check("history: path with shell characters survives the event log",
          line_has(out, "MODIFY ", "quote'\"$(x);&|.txt", NULL));
}

static void long_paths(void) {
    section("excessive path lengths");
    set_data("data_long");
    PATH_VAR(L, "long");
    mkdir_p(L);
    put(at("long/top.txt"), "top\n");

    /* 24 levels of 200-character names: about 4.8 KB, more than PATH_MAX (4096).
     * Built with mkdirat/openat because the full path is too long for mkdir(). */
    char comp[201];
    memset(comp, 'd', 200);
    comp[200] = 0;
    int fd = open(L, O_RDONLY | O_DIRECTORY);
    if (fd < 0) fatal(L);
    for (int level = 1; level <= 24; level++) {
        if (mkdirat(fd, comp, 0755) < 0) fatal("mkdirat");
        int nfd = openat(fd, comp, O_RDONLY | O_DIRECTORY);
        if (nfd < 0) fatal("openat");
        close(fd);
        fd = nfd;
        const char *fname = level == 10 ? "mid.txt" : level == 24 ? "deep.txt" : NULL;
        if (fname) {
            int f = openat(fd, fname, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (f < 0 || write(f, "x\n", 2) != 2) fatal(fname);
            close(f);
        }
    }
    close(fd);

    fdna("scan", L);
    check("scan: tree deeper than PATH_MAX does not crash", status == 0);
    check("scan: files within the limit are listed",
          contains(out, "top.txt") && contains(out, "mid.txt") && last_line_is(out, "2 file(s)"));
    check("scan: over-long path is reported, not truncated",
          !contains(out, "deep.txt") && contains(err, "path too long"));
    fdna("snapshot", L);
    fdna("check", L);
    check("check: over-long tree is stable (INTEGRITY: OK)", status == 0 && contains(out, "INTEGRITY: OK"));

    pid_t w = spawn(at("long.out"), at("long.err"), "watch", L);
    wait_for(at("long.out"), "Watching", 5000);
    append(at("long/top.txt"), "more\n");
    wait_for(at("long.out"), "top.txt", 5000);
    int st = stop_bg(w);
    char *wo = read_file(at("long.out"));
    check("watch: over-long tree still monitored, stops cleanly",
          st == 0 && line_has(wo, "MODIFY ", "top.txt", NULL));
    free(wo);
}

/* ------------------------------------------- part 3: runtime reliability */

static int count_event_lines(const char *text, int log_format) {
    int c = 0;
    for (const char *l = text; *l;) {
        const char *end = strchr(l, '\n');
        if (log_format ? (*l && *l != '#' && *l != '\n') : *l == '#') c++;
        if (!end) break;
        l = end + 1;
    }
    return c;
}

/* create (and close) a file without writing: exactly one IN_CREATE event */
static void touch_new(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) fatal(path);
    close(fd);
}

static void shutdown_tests(void) {
    section("graceful shutdown (signals, self-pipe, condition variables)");
    set_data("data_stop");
    PATH_VAR(R, "stop");
    PATH_VAR(so, "stop.out");
    mkdir_p(R);

    pid_t w = spawn(so, at("stop.err"), "watch", R);
    wait_for(so, "Watching", 5000);
    put(at("stop/a.txt"), "1\n");
    wait_for(so, "a.txt", 5000);
    int st = stop_bg_sig(w, SIGTERM);
    char *o = read_file(so);
    check("watch: SIGTERM stops cleanly (exit 0, \"Stopped.\")", st == 0 && contains(o, "Stopped."));
    free(o);

    /* Stop while thousands of events are in flight: the producer may be blocked
     * on the full queue (q_not_full) and the consumer must drain what was queued.
     * A deadlock shows up as a timeout; a lost wake-up as a missing log line. */
    char *log0 = read_file(at("data_stop/events.log"));
    int logged_before = count_event_lines(log0, 1);
    free(log0);
    w = spawn(so, at("stop.err"), "watch", R, "-b", "100000:1");
    wait_for(so, "Watching", 5000);
    for (int i = 0; i < 3000; i++) touch_new(at("stop/f%04d", i));
    st = stop_bg(w);
    o = read_file(so);
    char *log = read_file(at("data_stop/events.log"));
    int printed = count_event_lines(o, 0), logged = count_event_lines(log, 1) - logged_before;
    check("watch: SIGINT under load exits cleanly within the timeout", st == 0 && contains(o, "Stopped."));
    check("watch: every queued event is both printed and logged before exit", printed > 0 && printed == logged);
    free(o);
    free(log);
}

static void overflow_tests(void) {
    section("inotify queue overflow (evidence gap + rescan)");
    char *q = read_file("/proc/sys/fs/inotify/max_queued_events");
    long maxq = atol(q);
    free(q);
    if (maxq <= 0 || maxq > 200000) {
        skip_test("overflow is recorded and monitoring recovers", "max_queued_events unknown or too large");
        return;
    }
    set_data("data_ovf");
    PATH_VAR(R, "ovf");
    PATH_VAR(oo, "ovf.out");
    mkdir_p(R);
    mkdir_p(at("ovf/spam"));
    pid_t w = spawn(oo, at("ovf.err"), "watch", R, "-b", "1000000:1");
    wait_for(oo, "Watching", 5000);
    /* Freeze the watcher so it cannot read, then queue more events than the
     * kernel keeps: each file gives one CREATE and one DELETE. */
    kill(w, SIGSTOP);
    long files = maxq / 2 + 200;
    for (long i = 0; i < files; i++) {
        const char *p = at("ovf/spam/s%06ld", i);
        touch_new(p);
        unlink(p);
    }
    mkdir_p(at("ovf/gapdir")); /* its CREATE event is certainly lost */
    kill(w, SIGCONT);
    int seen = wait_for(oo, "OVERFLOW", 30000);
    char *o = read_file(oo);
    check("overflow: OVERFLOW event printed as an evidence-gap alert",
          seen && line_has(o, "OVERFLOW", "events lost", "evidence gap"));
    free(o);
    put(at("ovf/gapdir/after.txt"), "x\n");
    check("overflow: rescan watches a directory created during the gap",
          wait_for(oo, "gapdir/after.txt", 10000));
    int st = stop_bg(w);
    check("overflow: watcher still stops cleanly", st == 0);
    fdna("history", "-t", "OVERFLOW");
    check("overflow: gap recorded in the event log as an alert",
          line_has(out, "OVERFLOW", "rescanned", "[ALERT]"));
}

static void rename_tests(void) {
    section("directory rename / move / delete tracking");
    set_data("data_mv");
    PATH_VAR(R, "mv");
    PATH_VAR(mo, "mv.out");
    mkdir_p(R);
    mkdir_p(at("mv/a"));
    mkdir_p(at("mv/a/inner"));
    mkdir_p(at("mv/gone"));
    mkdir_p(at("mv/del"));
    mkdir_p(at("outside"));
    pid_t w = spawn(mo, at("mv.err"), "watch", R);
    wait_for(mo, "Watching", 5000);

    if (rename(at("mv/a"), at("mv/b")) < 0) fatal("rename");
    put(at("mv/b/x.txt"), "1\n");
    put(at("mv/b/inner/y.txt"), "1\n");
    wait_for(mo, "y.txt", 5000);
    char *o = read_file(mo);
    check("rename: events in a renamed directory use the new path",
          contains(o, " b/x.txt") && !contains(o, "a/x.txt"));
    check("rename: subdirectories of a renamed directory are updated",
          contains(o, " b/inner/y.txt") && !contains(o, "a/inner/y.txt"));
    free(o);

    if (rename(at("mv/gone"), at("outside/gone")) < 0) fatal("rename");
    put(at("mv/sync1"), "");
    wait_for(mo, "sync1", 5000); /* the unmatched MOVED_FROM was handled before this */
    put(at("outside/gone/z.txt"), "1\n");
    put(at("mv/sync2"), "");
    wait_for(mo, "sync2", 5000);
    o = read_file(mo);
    check("move out: directory moved out of the tree is no longer reported", !contains(o, "gone/z.txt"));
    free(o);

    if (rename(at("outside/gone"), at("mv/back")) < 0) fatal("rename");
    put(at("mv/sync3"), "");
    wait_for(mo, "sync3", 5000);
    put(at("mv/back/w.txt"), "1\n");
    check("move in: directory moved into the tree is watched", wait_for(mo, "back/w.txt", 5000));

    rm_at(AT_FDCWD, at("mv/del"));
    mkdir_p(at("mv/del"));
    put(at("mv/sync4"), "");
    wait_for(mo, "sync4", 5000);
    put(at("mv/del/q.txt"), "1\n");
    check("delete + recreate: new directory with the same name is watched", wait_for(mo, "del/q.txt", 5000));
    check("rename tests: watcher stops cleanly", stop_bg(w) == 0);
}

static void self_loop_tests(void) {
    section("data directory inside the monitored folder");
    PATH_VAR(R, "self");
    PATH_VAR(so, "self.out");
    mkdir_p(R);
    set_data("self/data"); /* not named .filedna, so the old name-based skip did not apply */
    pid_t w = spawn(so, at("self.err"), "watch", R);
    wait_for(so, "Watching", 5000);
    put(at("self/one.txt"), "1\n");
    wait_for(so, "one.txt", 5000);
    put(at("self/two.txt"), "1\n");
    wait_for(so, "two.txt", 5000);
    stop_bg(w);
    char *o = read_file(so);
    check("watch: own event log is not reported (no feedback loop)",
          !contains(o, "events.log") && count_event_lines(o, 0) <= 6);
    free(o);
    fdna("snapshot", R);
    fdna("check", R);
    check("check: data directory inside the folder is excluded (INTEGRITY: OK)",
          status == 0 && contains(out, "INTEGRITY: OK") && !contains(out, "data/"));

    set_data("self");
    fdna_t(5, "watch", R);
    check("watch: refuses to watch the data directory itself",
          status == 1 && contains(err, "data directory itself"));
}

static void log_format_tests(void) {
    section("event log format version");
    char *first = read_file(at("data/events.log"));
    check("new event log starts with the format header", !strncmp(first, "#filedna-log 2\n", 15));
    free(first);

    set_data("data_legacy");
    mkdir_p(DATA);
    /* written by a pre-Stage-4 build: no header, paths not escaped */
    put(at("data_legacy/events.log"), "1\t1700000000\tMODIFY\tback\\slash.txt\tPROTECTED\n"
                                      "2\t1700000001\tDELETE\told.txt\t-\n");
    fdna("history", "-f", "slash");
    check("legacy log: unescaped backslash path is read unchanged", contains(out, "back\\slash.txt"));

    PATH_VAR(R, "legacyroot");
    PATH_VAR(lo, "legacy.out");
    mkdir_p(R);
    pid_t w = spawn(lo, at("legacy.err"), "watch", R);
    wait_for(lo, "Watching", 5000);
    put(at("legacyroot/new\\one.txt"), "1\n");
    wait_for(lo, "one.txt", 5000);
    stop_bg(w);
    char *log = read_file(at("data_legacy/events.log"));
    check("legacy log: header appended before the first new record",
          contains(log, "old.txt\t-\n#filedna-log 2\n3\t") && contains(log, "new\\\\one.txt"));
    free(log);
    fdna("history");
    check("legacy log: old and new records both read correctly",
          contains(out, "back\\slash.txt") && line_has(out, "#3 ", "new\\one.txt", NULL) &&
              !contains(out, "backslash.txt"));
}

/* Run the TUI on a pseudo-terminal of the given size (posix_openpt; the child
 * makes it its controlling terminal with setsid). stderr goes to a file, so
 * anything written there would have landed on the user's screen. Waits until
 * `ready` was drawn, sends `keys`, then reads until the program exits. */
static char *tui_screen;
#define tui(cols, rows, ready, keys, ...) run_tui(cols, rows, ready, keys, __VA_ARGS__, (const char *)NULL)
static int run_tui(int cols, int rows, const char *ready, const char *keys, const char *first, ...) {
    va_list ap;
    va_start(ap, first);
    char **argv = make_argv(first, ap);
    va_end(ap);
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0 || grantpt(m) < 0 || unlockpt(m) < 0) fatal("posix_openpt");
    char slave[256];
    snprintf(slave, sizeof slave, "%s", ptsname(m));
    struct winsize ws = { .ws_row = (unsigned short)rows, .ws_col = (unsigned short)cols };
    ioctl(m, TIOCSWINSZ, &ws);
    const char *ep = at(".err");
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) fatal("fork");
    if (pid == 0) {
        setsid();
        int s = open(slave, O_RDWR);
        int fe = open(ep, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (s < 0 || fe < 0) _exit(126);
        ioctl(s, TIOCSWINSZ, &ws);
        dup2(s, STDIN_FILENO);
        dup2(s, STDOUT_FILENO);
        dup2(fe, STDERR_FILENO);
        close(s); close(fe); close(m);
        setenv("TERM", "xterm", 1);
        alarm(RUN_TIMEOUT);
        execv(argv[0], argv);
        _exit(127);
    }
    size_t cap = 1 << 16, n = 0;
    free(tui_screen);
    tui_screen = malloc(cap);
    if (!tui_screen) fatal("malloc");
    tui_screen[0] = 0;
    int sent = 0, reaped = 0, st = 0;
    for (int waited = 0; waited < 10000;) {
        struct pollfd pfd = { .fd = m, .events = POLLIN };
        int pr = poll(&pfd, 1, 50);
        if (pr == 0) waited += 50;
        if (pr > 0) {
            if (n + 4096 >= cap) {
                cap *= 2;
                tui_screen = realloc(tui_screen, cap);
                if (!tui_screen) fatal("realloc");
            }
            ssize_t r = read(m, tui_screen + n, cap - n - 1);
            if (r <= 0) break; /* EIO: the program closed the terminal */
            n += (size_t)r;
            tui_screen[n] = 0;
        }
        if (!sent && (!ready || strstr(tui_screen, ready))) {
            if (keys && write(m, keys, strlen(keys)) < 0) fatal("write pty");
            sent = 1;
        }
        if (waitpid(pid, &st, WNOHANG) == pid) { reaped = 1; break; }
    }
    if (!reaped) {
        for (int i = 0; i < 100 && !reaped; i++) {
            if (waitpid(pid, &st, WNOHANG) == pid) reaped = 1;
            else sleep_ms(50);
        }
        if (!reaped) {
            printf("      (tui did not exit, killing it)\n");
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
        }
    }
    status = decode(st);
    close(m);
    free(err);
    err = read_file(ep);
    return status;
}

static void tui_tests(void) {
    section("terminal interface on a pseudo-terminal");
    set_data("data_tui"); /* fresh: no baseline yet, so the UI hits an error at start */
    PATH_VAR(R, "t");

    tui(80, 24, "5 History", "q", "tui", R);
    check("tui: 'q' quits with exit status 0", status == 0);
    check("tui 80x24: all five tab names fully visible",
          contains(tui_screen, "1 Live") && contains(tui_screen, "2 Integrity") && contains(tui_screen, "3 Files") &&
              contains(tui_screen, "4 Time Machine") && contains(tui_screen, "5 History"));
    check("tui 80x24: LIVE clock shown without covering the tabs", contains(tui_screen, "LIVE "));

    tui(120, 30, "baseline.snap", "q", "tui", R);
    check("tui: error goes to the status bar ('! ...'), nothing written to the terminal's stderr",
          line_has(tui_screen, "! ", "data_tui/snapshots/baseline.snap", NULL) && err[0] == 0);

    tui(60, 20, "5 Hist", "q", "tui", R);
    check("tui 60x20: short tab names fit", contains(tui_screen, "4 Time") && contains(tui_screen, "5 Hist"));

    /* 'q' sent at once, before the screen is drawn: the stop request can come
     * before the watcher thread has even started (this used to hang in join). */
    int quick_ok = 1;
    for (int i = 0; i < 10 && quick_ok; i++) {
        tui(80, 24, NULL, "q", "tui", R);
        quick_ok = status == 0;
    }
    check("tui: immediate 'q' (before the watcher started) still exits, 10 of 10", quick_ok);

    set_data("t"); /* data directory == watched folder: the watcher refuses to start */
    tui(80, 24, NULL, NULL, "tui", R); /* no key sent: the program must exit on its own */
    check("tui: watcher failure is reported after the screen closes (exit 1)",
          status == 1 && contains(err, "data directory itself"));
}

/* ------------------------------------------- part 4: integrity and alerts */

/* number of lines that contain a, then b */
static int lines_with(const char *text, const char *a, const char *b) {
    int c = 0;
    for (const char *line = text; *line;) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        char *l = strndup(line, len);
        if (!l) fatal("strndup");
        const char *p = strstr(l, a);
        if (p && strstr(p + strlen(a), b)) c++;
        free(l);
        if (!end) break;
        line = end + 1;
    }
    return c;
}

static void alert_tests(void) {
    section("alert accuracy (write sessions, protected patterns, alert reasons)");
    set_data("data_alert");
    PATH_VAR(R, "alert");
    PATH_VAR(ao, "alert.out");
    mkdir_p(R);
    put(at("alert/big.bin"), "");
    fdna("snapshot", R);
    pid_t w = spawn(ao, at("alert.err"), "watch", R, "-p", "*.bin, *.cfg", "-b", "8:60");
    wait_for(ao, "Watching", 5000);

    /* One write session of 51 write() calls. Once the first MODIFY is printed
     * the watcher has drained the kernel queue, so each later write is a new
     * kernel event (the kernel only merges identical events still unread). */
    int fd = open(at("alert/big.bin"), O_WRONLY | O_APPEND);
    if (fd < 0) fatal("open big.bin");
    char chunk[4096];
    memset(chunk, 'x', sizeof chunk);
    if (write(fd, chunk, sizeof chunk) != (ssize_t)sizeof chunk) fatal("write");
    wait_for(ao, "big.bin", 5000);
    for (int i = 0; i < 50; i++) {
        if (write(fd, chunk, sizeof chunk) != (ssize_t)sizeof chunk) fatal("write");
        if (i % 10 == 0) sleep_ms(20);
    }
    close(fd);
    append(at("alert/big.bin"), "second session\n");
    fd = open(at("alert/big.bin"), O_WRONLY); /* opened for writing, nothing written */
    if (fd < 0) fatal("open big.bin");
    close(fd);
    put(at("alert/app.cfg"), "k=v\n");
    put(at("alert/sync"), "");
    wait_for(ao, "sync", 5000);
    stop_bg(w);
    char *wo = read_file(ao);
    check("watch: one MODIFY per write session (51 writes, then 1 append: 2 events)",
          lines_with(wo, "MODIFY", "big.bin") == 2);
    check("watch: many writes to one file raise no false burst alert", !contains(wo, "BURST"));
    check("watch: protect list with spaces ('*.bin, *.cfg') matches every pattern",
          line_has(wo, "MODIFY", "big.bin", "protected file") && line_has(wo, "app.cfg", "protected file", NULL));
    free(wo);

    fdna("history", "-f", "app.cfg");
    check("history: alert lines say why they are alerts", line_has(out, "app.cfg", "[ALERT] protected file", NULL));
    PATH_VAR(rp, "alert-report.txt");
    fdna("report", R, rp);
    char *r = read_file(rp);
    check("report: recorded alerts say why they are alerts",
          status == 0 && line_has(r, "big.bin", "[ALERT] protected file", NULL));
    free(r);
    tui(100, 30, "5 History", "5q", "tui", R); /* open the History tab, then quit */
    check("tui: History tab shows the alert reason", status == 0 && contains(tui_screen, "protected file"));
}

static void verify_tests(void) {
    section("baseline verification (missing baseline, unreadable files, safe saves)");
    set_data("data_verify");
    PATH_VAR(V, "verify");
    mkdir_p(V);
    put(at("verify/a.txt"), "a\n");
    put(at("verify/locked.txt"), "secret\n");

    fdna("check", V);
    check("check: missing baseline exits 1 and says how to create one",
          status == 1 && contains(err, "no such snapshot") && contains(err, "filedna snapshot"));

    fdna("snapshot", V);
    check("snapshot: no temporary file is left after a save",
          status == 0 && !exists(at("data_verify/snapshots/baseline.snap.tmp")));

    if (geteuid() == 0) {
        skip_test("unreadable files and read-only snapshot directory", "running as root");
        return;
    }
    chmod(at("verify/locked.txt"), 0);
    fdna("check", V);
    check("check: unreadable file is reported as UNREADABLE, not as DELETED",
          status == 1 && line_has(out, "UNREADABLE", "locked.txt", NULL) && !contains(out, "DELETED") &&
              contains(err, "not verified"));
    fdna("snapshot", V, "while-locked");
    fdna("check", V, "while-locked");
    check("check: a file unreadable in the snapshot is never reported as OK",
          status == 1 && line_has(out, "UNREADABLE", "locked.txt", NULL) && !contains(out, "INTEGRITY: OK"));
    chmod(at("verify/locked.txt"), 0644);

    /* The saved baseline is trusted: a save that fails must not destroy it. */
    char *before = read_file(at("data_verify/snapshots/baseline.snap"));
    put(at("verify/new.txt"), "n\n");
    chmod(at("data_verify/snapshots"), 0555);
    fdna("snapshot", V);
    int save_status = status;
    chmod(at("data_verify/snapshots"), 0755);
    char *after = read_file(at("data_verify/snapshots/baseline.snap"));
    fdna("check", V);
    check("snapshot: a failed save leaves the existing baseline intact",
          save_status == 1 && !strcmp(before, after) && line_has(out, "CREATED", "new.txt", NULL));
    free(before);
    free(after);
}

/* ------------------------------------------- part 5: directory events, options */

/* event id of the first line containing needle ("#12 ..." -> 12), 0 if none */
static long event_id_of(const char *text, const char *needle) {
    const char *p = strstr(text, needle);
    if (!p) return 0;
    while (p > text && p[-1] != '\n') p--;
    return *p == '#' ? atol(p + 1) : 0;
}

static void directory_event_tests(void) {
    section("directory create / delete / rename / move out / move in");
    set_data("data_dirs");
    PATH_VAR(R, "dirs");
    PATH_VAR(dout, "dirs.out");
    mkdir_p(R);
    mkdir_p(at("dirs/empty"));
    mkdir_p(at("dirs/ren"));
    mkdir_p(at("dirs/evidence"));
    put(at("dirs/evidence/a.log"), "log\n");
    mkdir_p(at("away"));
    mkdir_p(at("away/incoming"));
    pid_t w = spawn(dout, at("dirs.err"), "watch", R, "-p", "*.log", "-b", "1000:1");
    wait_for(dout, "Watching", 5000);

    if (rename(at("dirs/evidence"), at("away/evidence")) < 0) fatal("rename");
    if (rmdir(at("dirs/empty")) < 0) fatal("rmdir");
    mkdir_p(at("dirs/newdir"));
    if (rename(at("dirs/ren"), at("dirs/ren2")) < 0) fatal("rename");
    if (rename(at("away/incoming"), at("dirs/incoming")) < 0) fatal("rename");
    put(at("dirs/sync1"), "");
    wait_for(dout, "sync1", 5000); /* every directory event above was handled */
    put(at("dirs/newdir/n.txt"), "1\n");
    put(at("dirs/ren2/r.txt"), "1\n");
    put(at("dirs/incoming/i.txt"), "1\n");
    put(at("away/evidence/later.log"), "1\n");
    put(at("dirs/sync2"), "");
    wait_for(dout, "sync2", 5000);
    int st = stop_bg(w);
    char *o = read_file(dout);
    check("watch: directory create and delete are each reported once",
          count_of(o, " newdir/\n") == 1 && line_has(o, "CREATE", " newdir/", NULL) &&
              count_of(o, " empty/\n") == 1 && line_has(o, "DELETE", " empty/", NULL));
    check("watch: directory rename inside the tree is RENAME_FROM + RENAME_TO, once each",
          count_of(o, " ren/\n") == 1 && line_has(o, "RENAME_FROM", " ren/", NULL) &&
              count_of(o, " ren2/\n") == 1 && line_has(o, "RENAME_TO", " ren2/", NULL));
    check("watch: directory moved out of the tree is an alert",
          lines_with(o, "RENAME_FROM", "evidence/") == 1 &&
              line_has(o, "evidence/", "[ALERT: directory left the monitored tree]", NULL));
    check("watch: directory moved into the tree is reported",
          count_of(o, " incoming/\n") == 1 && line_has(o, "RENAME_TO", " incoming/", NULL));
    check("watch: tracking continues after directory events (new paths, nothing from outside)",
          contains(o, " newdir/n.txt") && contains(o, " ren2/r.txt") && contains(o, " incoming/i.txt") &&
              !contains(o, "later.log") && st == 0);
    free(o);

    fdna("history", "-t", "RENAME_FROM");
    long id = event_id_of(out, "evidence/");
    check("history: moved-out directory listed with its alert reason",
          id > 0 && line_has(out, "evidence/", "[ALERT] directory left the monitored tree", NULL));
    char ids[32];
    snprintf(ids, sizeof ids, "%ld", id);
    fdna("replay", ids, "60");
    check("replay: centred on the moved-out directory, shows the other directory events",
          status == 0 && line_has(out, ">>", "evidence/", NULL) && contains(out, "newdir/") && contains(out, "empty/"));
}

static void option_tests(void) {
    section("burst option checking");
    set_data("data_opts");
    PATH_VAR(R, "dirs");
    static const char *bad[] = { "abc", "5", "1:5", "5:0", "5:5x", "-3:5" };
    int all_rejected = 1;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        fdna_t(5, "watch", R, "-b", bad[i]);
        if (status != 1 || !contains(err, "invalid -b")) all_rejected = 0;
    }
    check("watch: malformed -b values are rejected with a message (exit 1)", all_rejected);
    fdna_t(5, "watch", R, "-b");
    check("watch: -b without a value is rejected", status == 1 && contains(err, "invalid -b"));
    fdna_t(5, "tui", R, "-b", "0:0");
    check("tui: invalid -b is rejected before the screen opens", status == 1 && contains(err, "invalid -b"));
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s path/to/filedna\n", argv[0]);
        return 2;
    }
    if (!realpath(argv[1], BIN) || access(BIN, X_OK) < 0) fatal(argv[1]);
    const char *tmp = getenv("TMPDIR");
    snprintf(D, sizeof D, "%s/filedna-test.XXXXXX", tmp && *tmp ? tmp : "/tmp");
    if (!mkdtemp(D)) fatal("mkdtemp");
    if (chdir(D) < 0) fatal(D); /* relative paths (and any injected command) land here */
    alarm(SUITE_TIMEOUT);
    printf("FileDNA tests: %s\nwork dir: %s\n", BIN, D);

    original_suite();
    snapshot_listing();
    invalid_directories();
    unusual_names();
    long_paths();
    shutdown_tests();
    overflow_tests();
    rename_tests();
    self_loop_tests();
    log_format_tests();
    tui_tests();
    alert_tests();
    verify_tests();
    directory_event_tests();
    option_tests();

    free(out);
    free(tui_screen);
    free(err);
    if (chdir("/") < 0) fatal("/");
    if (getenv("FILEDNA_KEEP")) printf("\nkept %s\n", D);
    else rm_at(AT_FDCWD, D);
    printf("\n%d passed, %d failed, %d skipped\n", pass, fail, skip);
    return fail ? 1 : 0;
}
