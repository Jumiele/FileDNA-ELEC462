#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "filedna.h"

static void usage(void) {
    puts("FileDNA - file integrity monitor and investigation tool\n"
         "ELEC462 System Programming - Team 11: Aruzhan Urkimbayeva, Kaisar Kyilau, Zhumadil Ryskul\n\n"
         "Usage: filedna [-d DATADIR] <command> [args]\n\n"
         "  scan <dir>                      list files with size, mode, mtime, SHA-256\n"
         "  snapshot <dir> [name]           save a snapshot (default name: baseline)\n"
         "  snapshots                       list saved snapshots\n"
         "  check <dir> [name]              compare directory with a snapshot (exit 1 if changed)\n"
         "  diff <nameA> <nameB>            Time Machine: compare two snapshots\n"
         "  watch <dir> [-p globs] [-b N:SECS]\n"
         "                                  live monitor; -p protected files (e.g. '*.c,secret.*'),\n"
         "                                  -b burst alert after N events within SECS (default 10:5)\n"
         "  tui <dir> [-p globs] [-b N:SECS]\n"
         "                                  full-screen terminal interface (live events, check, report)\n"
         "  history [-f text] [-t TYPE] [-s secs]\n"
         "                                  search recorded events\n"
         "  replay <event-id> [secs]        incident replay around an event (default 30)\n"
         "  report <dir> <outfile> [name]   write an incident report");
}

static int cmd_scan(const char *dir) {
    Snapshot s;
    snap_init(&s);
    if (snap_scan(&s, dir) < 0) return 1;
    for (size_t i = 0; i < s.n; i++) {
        char ts[32];
        fmt_time(s.v[i].mtime, ts, sizeof ts);
        printf("%.12s  %-6o %9lld  %s  %s%s\n", s.v[i].hash, (unsigned)s.v[i].mode,
               (long long)s.v[i].size, ts, s.v[i].path, s.v[i].kind == 'l' ? "  (symlink)" : "");
    }
    printf("%zu file(s)\n", s.n);
    snap_free(&s);
    return 0;
}

/* Lists saved snapshots with opendir/readdir (no shell is started, so the
 * data directory name cannot inject commands). No snapshots yet: no output, exit 0. */
static int cmd_snapshots(void) {
    char **names;
    size_t n;
    if (snap_list(&names, &n) < 0) { perror(data_dir()); return 1; }
    for (size_t i = 0; i < n; i++) puts(names[i]);
    snap_list_free(names, n);
    return 0;
}

int main(int argc, char **argv) {
    /* Load the time zone once, before any thread starts: localtime_r() is not
     * required to do it (POSIX), and doing it lazily from two threads is what
     * helgrind reported as a race inside glibc. */
    tzset();
    int a = 1;
    if (a + 1 < argc && !strcmp(argv[a], "-d")) { set_data_dir(argv[a + 1]); a += 2; }
    if (a >= argc) { usage(); return 1; }
    const char *cmd = argv[a++];
    int left = argc - a;
    char **av = argv + a;

    if (!strcmp(cmd, "scan") && left >= 1) return cmd_scan(av[0]);
    if (!strcmp(cmd, "snapshots")) return cmd_snapshots();

    if (!strcmp(cmd, "snapshot") && left >= 1) {
        Snapshot s;
        snap_init(&s);
        if (snap_scan(&s, av[0]) < 0 || snap_save(&s, left > 1 ? av[1] : "baseline") < 0) return 1;
        printf("Saved snapshot '%s' (%zu files)\n", left > 1 ? av[1] : "baseline", s.n);
        snap_free(&s);
        return 0;
    }
    if (!strcmp(cmd, "check") && left >= 1) {
        Snapshot base, now;
        snap_init(&base); snap_init(&now);
        if (snap_load(&base, left > 1 ? av[1] : "baseline") < 0 || snap_scan(&now, av[0]) < 0) return 1;
        int d = snap_diff(&base, &now, stdout);
        puts(d ? "INTEGRITY: CHANGED" : "INTEGRITY: OK");
        snap_free(&base); snap_free(&now);
        return d ? 1 : 0;
    }
    if (!strcmp(cmd, "diff") && left >= 2) {
        Snapshot x, y;
        snap_init(&x); snap_init(&y);
        if (snap_load(&x, av[0]) < 0 || snap_load(&y, av[1]) < 0) return 1;
        char ta[32], tb[32];
        fmt_time(x.taken, ta, sizeof ta);
        fmt_time(y.taken, tb, sizeof tb);
        printf("%s (%s)  ->  %s (%s)\n", av[0], ta, av[1], tb);
        int d = snap_diff(&x, &y, stdout);
        if (!d) puts("  no differences");
        snap_free(&x); snap_free(&y);
        return 0;
    }
    if ((!strcmp(cmd, "watch") || !strcmp(cmd, "tui")) && left >= 1) {
        const char *protect = NULL;
        int bn = 10, bs = 5;
        for (int i = 1; i < left; i++) {
            if (!strcmp(av[i], "-p") && i + 1 < left) protect = av[++i];
            else if (!strcmp(av[i], "-b")) {
                char extra;
                const char *v = i + 1 < left ? av[++i] : "";
                if (sscanf(v, "%d:%d%c", &bn, &bs, &extra) != 2 || bn < 2 || bs < 1) {
                    fprintf(stderr, "invalid -b '%s': expected N:SECS with N >= 2 and SECS >= 1 (e.g. -b 10:5)\n", v);
                    return 1;
                }
            }
        }
        if (!strcmp(cmd, "tui")) return tui_run(av[0], protect, bn, bs);
        return watch_run(av[0], protect, bn, bs);
    }
    if (!strcmp(cmd, "history")) {
        const char *file = NULL, *type = NULL;
        long since = 0;
        for (int i = 0; i < left; i++) {
            if (!strcmp(av[i], "-f") && i + 1 < left) file = av[++i];
            else if (!strcmp(av[i], "-t") && i + 1 < left) type = av[++i];
            else if (!strcmp(av[i], "-s") && i + 1 < left) since = atol(av[++i]);
        }
        history_show(file, type, since, stdout);
        return 0;
    }
    if (!strcmp(cmd, "replay") && left >= 1)
        return replay_show(atol(av[0]), left > 1 ? atoi(av[1]) : 30, stdout) < 0;
    if (!strcmp(cmd, "report") && left >= 2) {
        int d = report_write(av[0], left > 2 ? av[2] : "baseline", av[1]);
        if (d < 0) return 1;
        printf("Report written to %s (%d difference(s))\n", av[1], d);
        return 0;
    }
    usage();
    return 1;
}
