#ifndef FILEDNA_H
#define FILEDNA_H

#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>
#include <time.h>

#define HASH_HEX 65
/* Stored instead of a hash for a file that exists but could not be read, so
 * it is reported as unverifiable rather than as deleted. Never equal to a hash. */
#define HASH_UNREADABLE "unreadable"

typedef struct {
    char *path;            /* relative to the scanned root */
    char hash[HASH_HEX];
    off_t size;
    mode_t mode;
    time_t mtime;
    char kind;             /* 'f' regular file, 'l' symbolic link */
} Entry;

typedef struct {
    Entry *v;
    size_t n, cap;
    char root[4096];
    time_t taken;
} Snapshot;

/* util.c */
_Noreturn void die(const char *msg);
char *xstrdup(const char *s);
int ensure_dir(const char *path);
const char *data_dir(void);
void set_data_dir(const char *d);
void snap_path(char *out, size_t n, const char *name);
void log_path(char *out, size_t n);
void fmt_time(time_t t, char *out, size_t n);
/* "a/b" into out; b == "" copies a. Returns 0, or -1 with errno = ENAMETOOLONG
 * if the result does not fit (nothing is silently truncated). */
int path_join(char *out, size_t n, const char *a, const char *b);
/* Snapshot and event-log fields are tab-separated, one record per line.
 * Paths are written escaped (\\ \t \n \r) so any legal file name round-trips. */
void fput_field(FILE *f, const char *s);
void field_unescape(char *s);
/* 1 if name is usable as a snapshot name: not empty, no '/', no control chars. */
int snap_name_ok(const char *name);

/* hash.c */
int sha256_file(const char *path, char *hex_out);
int sha256_buf(const void *data, size_t len, char *hex_out);

/* snapshot.c */
void snap_init(Snapshot *s);
void snap_free(Snapshot *s);
void snap_add(Snapshot *s, const Entry *e);
int snap_scan(Snapshot *s, const char *root);
int snap_save(const Snapshot *s, const char *name);
int snap_load(Snapshot *s, const char *name);
void snap_sort(Snapshot *s);
/* Saved snapshot names (without ".snap"), sorted. A missing snapshot directory
 * gives 0 names. Returns 0, or -1 with errno set. Free with snap_list_free. */
int snap_list(char ***names, size_t *n);
void snap_list_free(char **names, size_t n);
/* returns number of differences, prints them; an unreadable file on either
 * side always counts (its content cannot be verified) */
int snap_diff(const Snapshot *a, const Snapshot *b, FILE *out);

/* watch.c */
typedef void (*EventSink)(long id, time_t when, const char *type, const char *path,
                          const char *alert, void *ud);
int watch_run(const char *root, const char *protect_csv, int burst_n, int burst_secs);
/* Runs until SIGINT/SIGTERM or watch_stop(). Intended to run once per process:
 * a watch_stop() issued before or during the run (from any thread) is never
 * lost. watch_stop() is async-signal-safe. */
int watch_run_ex(const char *root, const char *protect_csv, int burst_n, int burst_secs,
                 EventSink sink, void *ud);
void watch_stop(void);

/* tui.c */
int tui_run(const char *root, const char *protect_csv, int burst_n, int burst_secs);

/* history.c */
/* Readable reason for an alert code from the event log ("PROTECTED", "BURST",
 * "GAP", "MOVED_OUT"); unknown codes are returned unchanged. */
const char *alert_reason(const char *alert);
int history_show(const char *file, const char *type, long since_secs, FILE *out);
int replay_show(long alert_id, int window_secs, FILE *out);
int report_write(const char *root, const char *snap_name, const char *outfile);

#endif
