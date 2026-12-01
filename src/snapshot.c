#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <limits.h>
#include <unistd.h>
#include <errno.h>
#include "filedna.h"

void snap_init(Snapshot *s) { memset(s, 0, sizeof *s); }

void snap_free(Snapshot *s) {
    for (size_t i = 0; i < s->n; i++) free(s->v[i].path);
    free(s->v);
    snap_init(s);
}

void snap_add(Snapshot *s, const Entry *e) {
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 64;
        s->v = realloc(s->v, s->cap * sizeof *s->v);
        if (!s->v) die("realloc");
    }
    s->v[s->n] = *e;
    s->v[s->n].path = xstrdup(e->path);
    s->n++;
}

static int cmp_entry(const void *a, const void *b) {
    return strcmp(((const Entry *)a)->path, ((const Entry *)b)->path);
}

void snap_sort(Snapshot *s) { qsort(s->v, s->n, sizeof *s->v, cmp_entry); }

/* The data directory (snapshots, event log) may lie inside the scanned tree;
 * it is recognised by device + inode and never included in a snapshot. */
static struct stat g_data_st;
static int g_have_data;

static void walk(Snapshot *s, const char *root, const char *rel) {
    char dir[PATH_MAX];
    if (path_join(dir, sizeof dir, root, rel) < 0) {
        fprintf(stderr, "skip %s/%s: path too long\n", root, rel);
        return;
    }
    DIR *d = opendir(dir);
    if (!d) { fprintf(stderr, "skip %s: cannot open\n", dir); return; }
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (!strcmp(de->d_name, ".filedna")) continue;
        char r[PATH_MAX], full[PATH_MAX];
        if ((*rel ? path_join(r, sizeof r, rel, de->d_name) : path_join(r, sizeof r, de->d_name, "")) < 0 ||
            path_join(full, sizeof full, root, r) < 0) {
            fprintf(stderr, "skip %s/%s/%s: path too long\n", root, rel, de->d_name);
            continue;
        }
        struct stat st;
        if (lstat(full, &st) < 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (g_have_data && st.st_dev == g_data_st.st_dev && st.st_ino == g_data_st.st_ino) continue;
            walk(s, root, r);
        } else if (S_ISREG(st.st_mode)) {
            Entry e = {0};
            e.path = r;
            e.size = st.st_size;
            e.mode = st.st_mode & 07777;
            e.mtime = st.st_mtime;
            e.kind = 'f';
            if (sha256_file(full, e.hash) < 0) {
                if (errno == ENOENT) continue; /* removed while we were scanning */
                fprintf(stderr, "warning: cannot read %s (%s): content not verified\n", full, strerror(errno));
                snprintf(e.hash, sizeof e.hash, "%s", HASH_UNREADABLE);
            }
            snap_add(s, &e);
        } else if (S_ISLNK(st.st_mode)) {
            /* a symlink is tracked by its target text; it is never followed */
            char target[PATH_MAX];
            ssize_t n = readlink(full, target, sizeof target - 1);
            if (n < 0) continue;
            target[n] = 0;
            Entry e = {0};
            e.path = r;
            e.size = n;
            e.mode = 0;
            e.mtime = st.st_mtime;
            e.kind = 'l';
            if (sha256_buf(target, (size_t)n, e.hash) < 0) continue;
            snap_add(s, &e);
        }
    }
    closedir(d);
}

int snap_scan(Snapshot *s, const char *root) {
    char abs[PATH_MAX];
    if (!realpath(root, abs)) { perror(root); return -1; }
    struct stat st;
    if (stat(abs, &st) < 0) { perror(root); return -1; }
    if (!S_ISDIR(st.st_mode)) { fprintf(stderr, "%s: Not a directory\n", root); return -1; }
    if (path_join(s->root, sizeof s->root, abs, "") < 0) { perror(root); return -1; }
    s->taken = time(NULL);
    g_have_data = stat(data_dir(), &g_data_st) == 0;
    walk(s, abs, "");
    snap_sort(s);
    return 0;
}

int snap_save(const Snapshot *s, const char *name) {
    char dir[4096], path[4096];
    if (!snap_name_ok(name)) { fprintf(stderr, "invalid snapshot name '%s'\n", name); return -1; }
    if (path_join(dir, sizeof dir, data_dir(), "snapshots") < 0) { perror(data_dir()); return -1; }
    if (ensure_dir(dir) < 0) { perror(dir); return -1; }
    snap_path(path, sizeof path, name);
    /* Written to a temporary file and renamed over the old one: a failed or
     * interrupted save never leaves a truncated (and still trusted) baseline. */
    char tmp[4096 + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) { perror(tmp); return -1; }
    /* format 2: paths are escaped with fput_field (format 1 wrote them raw) */
    fputs("#filedna 2\n#root\t", f);
    fput_field(f, s->root);
    fprintf(f, "\n#taken\t%ld\n", (long)s->taken);
    for (size_t i = 0; i < s->n; i++) {
        const Entry *e = &s->v[i];
        fprintf(f, "%s\t", e->hash);
        fput_field(f, e->path);
        fprintf(f, "\t%lld\t%o\t%ld\t%c\n", (long long)e->size, (unsigned)e->mode, (long)e->mtime,
                e->kind ? e->kind : 'f');
    }
    int bad = fflush(f) != 0 || fsync(fileno(f)) != 0;
    if (fclose(f) != 0) bad = 1;
    if (bad || rename(tmp, path) < 0) {
        perror(tmp);
        unlink(tmp);
        return -1;
    }
    return 0;
}

int snap_load(Snapshot *s, const char *name) {
    char path[4096];
    if (!snap_name_ok(name)) { fprintf(stderr, "invalid snapshot name '%s'\n", name); return -1; }
    snap_path(path, sizeof path, name);
    FILE *f = fopen(path, "r");
    if (!f && errno == ENOENT) {
        fprintf(stderr, "%s: no such snapshot (save one first: filedna snapshot <dir> %s)\n", path, name);
        return -1;
    }
    if (!f) { perror(path); return -1; }
    char line[8192];
    int version = 1;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        if (!strncmp(line, "#filedna ", 9)) { version = atoi(line + 9); continue; }
        if (!strncmp(line, "#root\t", 6)) {
            if (version >= 2) field_unescape(line + 6);
            if (path_join(s->root, sizeof s->root, line + 6, "") < 0) {
                fprintf(stderr, "%s: root path too long\n", path);
                fclose(f);
                return -1;
            }
            continue;
        }
        if (!strncmp(line, "#taken\t", 7)) { s->taken = atol(line + 7); continue; }
        if (line[0] == '#' || !line[0]) continue;
        char *save, *hash = strtok_r(line, "\t", &save), *p = strtok_r(NULL, "\t", &save);
        char *sz = strtok_r(NULL, "\t", &save), *mo = strtok_r(NULL, "\t", &save), *mt = strtok_r(NULL, "\t", &save);
        char *kd = strtok_r(NULL, "\t", &save);
        if (!hash || !p || !sz || !mo || !mt) continue;
        if (version >= 2) field_unescape(p);
        Entry e = {0};
        e.path = p;
        snprintf(e.hash, sizeof e.hash, "%s", hash);
        e.size = atoll(sz);
        e.mode = (mode_t)strtol(mo, NULL, 8);
        e.mtime = atol(mt);
        e.kind = kd && kd[0] == 'l' ? 'l' : 'f';
        snap_add(s, &e);
    }
    fclose(f);
    snap_sort(s);
    return 0;
}

int snap_diff(const Snapshot *a, const Snapshot *b, FILE *out) {
    size_t i = 0, j = 0;
    int diffs = 0;
    while (i < a->n || j < b->n) {
        int c;
        if (i >= a->n) c = 1;
        else if (j >= b->n) c = -1;
        else c = strcmp(a->v[i].path, b->v[j].path);
        if (c < 0) {
            fprintf(out, "  - DELETED   %s\n", a->v[i].path);
            diffs++; i++;
        } else if (c > 0) {
            fprintf(out, "  + CREATED   %s\n", b->v[j].path);
            diffs++; j++;
        } else {
            const Entry *x = &a->v[i], *y = &b->v[j];
            if (x->kind != y->kind) {
                fprintf(out, "  ~ MODIFIED  %s  (%s -> %s)\n", x->path,
                        x->kind == 'l' ? "symlink" : "file", y->kind == 'l' ? "symlink" : "file");
                diffs++;
            } else if (!strcmp(x->hash, HASH_UNREADABLE) || !strcmp(y->hash, HASH_UNREADABLE)) {
                fprintf(out, "  ? UNREADABLE %s  (content not verified: unreadable %s)\n", x->path,
                        strcmp(y->hash, HASH_UNREADABLE) ? "in the snapshot" : "now");
                diffs++;
            } else if (strcmp(x->hash, y->hash)) {
                if (x->kind == 'l') fprintf(out, "  ~ MODIFIED  %s  (symlink target changed)\n", x->path);
                else fprintf(out, "  ~ MODIFIED  %s  (%lld -> %lld bytes)\n", x->path,
                             (long long)x->size, (long long)y->size);
                diffs++;
            } else if (x->mode != y->mode) {
                fprintf(out, "  ! PERMS     %s  (%o -> %o)\n", x->path, (unsigned)x->mode, (unsigned)y->mode);
                diffs++;
            }
            i++; j++;
        }
    }
    return diffs;
}

static int cmp_name(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int snap_list(char ***names, size_t *n) {
    char dir[4096];
    *names = NULL;
    *n = 0;
    if (path_join(dir, sizeof dir, data_dir(), "snapshots") < 0) return -1;
    DIR *d = opendir(dir);
    if (!d) return errno == ENOENT ? 0 : -1;
    size_t cap = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        size_t l = strlen(de->d_name);
        if (de->d_name[0] == '.' || l <= 5 || strcmp(de->d_name + l - 5, ".snap")) continue;
        if (*n == cap) {
            cap = cap ? cap * 2 : 16;
            char **nv = realloc(*names, cap * sizeof *nv);
            if (!nv) die("realloc");
            *names = nv;
        }
        (*names)[*n] = xstrdup(de->d_name);
        (*names)[*n][l - 5] = 0;
        (*n)++;
    }
    closedir(d);
    if (*n) qsort(*names, *n, sizeof **names, cmp_name);
    return 0;
}

void snap_list_free(char **names, size_t n) {
    for (size_t i = 0; i < n; i++) free(names[i]);
    free(names);
}
