# FileDNA developer guide

ELEC462 System Programming (Kyungpook National University), Team 11.
This guide is for the three team members: how the program is built, how the
pieces fit together, the rules we follow when changing it, and what it cannot
do yet. User-facing documentation is in [`../README.md`](../README.md); the live
demo script is in [`DEMO.md`](DEMO.md).

## 1. Course requirements and where they are met

| Requirement | How FileDNA meets it | Evidence |
|---|---|---|
| Ubuntu 24.04, C | C11 (`-std=c11`), built and tested on Ubuntu 24.04 | `make`, `make test` |
| 500+ meaningful lines | about 1,970 non-blank, non-comment lines in `src/` (plus about 990 in `tests/`) | count with `gcc -fpreprocessed -dD -E -P` (strips comments), then drop blank lines |
| 5+ distinct system calls | 19 called directly (section 4) | `grep` in `src/` |
| 3+ independent core functions | scan + SHA-256, live monitoring, snapshot/Time Machine, history + replay + report | CLI commands in README |
| Advanced techniques | inotify (with overflow recovery and rename tracking), POSIX threads, mutex + condition variables (bounded producer/consumer queue), C11 atomics, `sigaction` with the self-pipe trick, `poll` on two descriptors, `dup2` redirection, ncurses multi-threaded UI | `src/watch.c`, `src/tui.c` |
| Working Makefile | separate objects, dependency tracking, `pkg-config`, `all`/`test`/`clean` | `Makefile` |
| No other languages or shell scripts | product, tests and build are C + Makefile only; the demo is a typed walkthrough (`DEMO.md`); the program never starts a shell (no `system`/`popen`) | `make test` "snapshot listing" tests |

## 2. Architecture

```
            +-----------+     argv      +---------------------------------+
  user ---> |  main.c   | ------------> | scan / snapshot / check / diff  | snapshot.c + hash.c
            |  (CLI)    |               | history / replay / report       | history.c
            +-----------+               | watch                           | watch.c
                  |                     +---------------------------------+
                  | tui                          ^
                  v                              | EventSink callback
            +-----------+   pthread   +----------+----------+
            |  tui.c    | ----------> | watch_run_ex()      |
            | (ncurses, |             |  producer thread    |  inotify fd --poll--> read()
            |  main     | <-- mutex --|  consumer thread    |  --> events.log
            |  thread)  |   ring buf  +---------------------+
            +-----------+
```

**Live monitoring (watch.c).** `inotify_init1` creates the watch descriptor;
`add_watch_tree` adds one watch per directory (recursively, and again whenever a
new directory appears). The *producer* thread waits with
`poll()` on two descriptors, the inotify fd and the read end of a wake-up pipe,
`read()`s the packed `struct inotify_event` records and pushes
`(time, type, path, alert code)` into a bounded ring buffer of 1024 entries. The *consumer* thread pops them, applies the alert
rules (protected-file globs with `fnmatch`, burst of N events in S seconds),
assigns the event id, appends to `events.log` and either prints the event or
passes it to the TUI through the `EventSink` callback.

The queue is guarded by one mutex and two condition variables: `q_not_empty`
(consumer sleeps while empty) and `q_not_full` (producer sleeps while full).

*Shutdown.* The stop request `g_stop` is a C11 `atomic_int` (lock-free, so it
is both async-signal-safe and race-free between threads). The SIGINT/SIGTERM
handler, and `watch_stop()` from the TUI thread, only store 1 into it and
`write()` one byte to a non-blocking self-pipe; that wakes the producer's
`poll()` at once. The producer leaves its loop, sets `g_done` under the mutex
and broadcasts `q_not_empty`, so the consumer drains everything still queued
and exits; `watch_run_ex` joins both threads. The pipe is created once and
never closed, so a late signal can never write to a closed or reused
descriptor, and `g_stop` is never reset, so a stop requested before the
watcher thread got going is not lost.

*Directory renames.* inotify reports a rename as `MOVED_FROM` + `MOVED_TO` with
the same cookie. For a directory, the `MOVED_FROM` is kept as pending: if the
matching `MOVED_TO` follows, the stored paths of that directory and all its
subdirectories are rewritten (the kernel watches follow the inodes); if any
other event or a quiet `poll()` timeout comes first, the directory left the
tree and its watches are removed with `inotify_rm_watch`. A `MOVED_TO` without
partner (moved in from outside) is watched like a new directory. `IN_IGNORED`
(directory deleted) removes the table entry.

*Write sessions.* The kernel sends `IN_MODIFY` for every `write()`: copying one
8 MB file produced about 400 `MODIFY` events, each a protected-file alert, and
a false burst alert. The producer therefore reports only the first `IN_MODIFY`
after a file was opened for writing and ignores the rest until
`IN_CLOSE_WRITE` closes that session; opening a file for writing without
writing reports nothing. Open sessions are kept in a small table keyed by
watch descriptor + name (still valid when a parent directory is renamed),
cleared for a name on create/delete/rename, for a directory on `IN_IGNORED`
and completely on queue overflow. Content changes are confirmed by SHA-256 in
`check`, not in the watcher (hashing on every event would race with the
writer and slow the event path).

*Directory events.* Directory `CREATE`/`DELETE` and renames are logged with a
trailing `/`. A directory `MOVED_FROM` is held until its partner arrives: with
the matching `MOVED_TO` it becomes `RENAME_FROM old/` + `RENAME_TO new/` (pushed
together, so they are adjacent in the log); without one (moved out of the tree)
it becomes `RENAME_FROM dir/` with alert `MOVED_OUT` ("directory left the
monitored tree"), since its files leave without any per-file event. The
producer sets this alert code on the queued event (`Ev.alert`, also used for
`GAP`); the consumer applies the protected-file rule only to events without one.
A directory moved in from outside gives `RENAME_TO dir/`; its existing files are
not listed one by one (`check` shows them).

*Queue overflow.* If the kernel's queue fills up (`IN_Q_OVERFLOW`), events
were lost. FileDNA records an `OVERFLOW` event with alert `GAP` ("evidence
gap") and walks the tree again: every directory found is re-watched with its
current path, entries not seen are dropped. Files changed during the gap are
not listed; run `check` against a snapshot to see the net effect.

*Own data.* The data directory (event log, snapshots) is recognised by
device + inode and never watched or scanned, even when it lies inside the
monitored folder; watching the data directory itself is refused, because
every log write would be reported as an event (a feedback loop).

**Terminal UI (tui.c).** The UI runs in the main thread and the watcher in a
second pthread. Events arrive through `sink()`, which copies them into a
1000-row ring under a separate mutex; the UI redraws every 150 ms
(`timeout(150)` on `getch`). `watcher_done` is a C11 atomic. The other tabs
call the same library functions as the CLI (`snap_scan`, `snap_diff`,
`history_show`, ...). While ncurses owns the screen, file descriptor 2 is
redirected with `dup2` into a non-blocking pipe; the UI drains it every tick
and shows the last line in the status bar (red, `! ...`), so `perror` output
from library code never lands on the screen. If the watcher cannot start,
its error is printed after the screen is closed and the exit status is 1.
`main()` calls `tzset()` before any thread starts, so `localtime_r` in two
threads never initialises the time zone concurrently.

## 3. Module responsibilities

| File | Owns | Main functions |
|---|---|---|
| `src/main.c` | command-line parsing and dispatch | `main`, `cmd_scan`, `cmd_snapshots` |
| `src/hash.c` | SHA-256 via OpenSSL EVP | `sha256_file`, `sha256_buf` |
| `src/snapshot.c` | recursive scan, snapshot file format, diff engine, snapshot listing | `snap_scan`, `snap_save`, `snap_load`, `snap_diff`, `snap_list` |
| `src/watch.c` | inotify, producer/consumer threads, alert rules, event log writing | `watch_run_ex`, `watch_stop` |
| `src/history.c` | event-log parsing, search, incident replay, report, alert wording | `history_show`, `replay_show`, `report_write`, `alert_reason` |
| `src/tui.c` | ncurses interface (5 tabs) | `tui_run` |
| `src/util.c` | paths, data directory, time formatting, field escaping | `path_join`, `fput_field`, `field_unescape`, `snap_name_ok` |
| `src/filedna.h` | shared types (`Entry`, `Snapshot`) and all prototypes | |
| `tests/test_filedna.c` | automated tests (separate program) | `make test` |

### Data files (inside the data directory, default `./.filedna`, set with `-d`)

* `snapshots/<name>.snap`: header `#filedna 2`, `#root`, `#taken`, then one
  line per entry: `hash TAB path TAB size TAB mode(octal) TAB mtime TAB kind(f|l)`.
  A file that exists but cannot be read is stored with the hash `unreadable`;
  `check`/`diff` always report it as `? UNREADABLE` (content not verified), so
  it is never shown as deleted and never passes as OK. A snapshot is written to
  `<name>.snap.tmp`, `fsync`ed and `rename`d over the old file, so a failed or
  interrupted save never damages an existing (trusted) baseline.
* `events.log`: one line per event: `id TAB epoch TAB TYPE TAB path TAB alert`.
  A line `#filedna-log 2` switches the lines after it to escaped paths. Logs
  from older builds have no header (raw paths); when FileDNA appends to such a
  log it first writes the header, so old lines stay readable as they are and
  new lines are escaped. `TYPE` includes `OVERFLOW` (alert `GAP`).

Paths are written with `fput_field`, which escapes `\` `TAB` `LF` `CR` as
`\\ \t \n \r`, and read back with `field_unescape`; so a file name containing a
tab or newline cannot break a record. Snapshots written by older builds
(`#filedna 1`) are still read, without unescaping.

## 4. System calls used directly

| Call | Where | Why |
|---|---|---|
| `open`, `read`, `close` | hash.c, watch.c, tui.c | stream file contents into SHA-256; read inotify records; drain the stderr pipe |
| `write` | watch.c | wake the producer from the signal handler (self-pipe) |
| `pipe2` | watch.c, tui.c | self-pipe for shutdown; stderr capture pipe (both non-blocking) |
| `dup`, `dup2` | tui.c | redirect fd 2 while ncurses owns the screen, restore it afterwards |
| `lstat` | snapshot.c, watch.c | file type, size, mode, mtime without following links |
| `stat` | snapshot.c, watch.c, tui.c | check that the target is a directory |
| `readlink` | snapshot.c | fingerprint a symlink by its target text |
| `mkdir` | util.c | create the data directory tree |
| `fsync`, `rename`, `unlink` | snapshot.c | save a snapshot atomically; remove the temporary file if saving failed |
| `inotify_init1`, `inotify_add_watch`, `inotify_rm_watch` | watch.c | kernel file-change notifications; drop watches of directories that left the tree |
| `poll` | watch.c | wait on the inotify fd and the wake-up pipe |
| `sigaction` | watch.c | clean shutdown on SIGINT/SIGTERM |

Further kernel calls are made through library functions: `opendir`/`readdir`
(`openat`, `getdents64`), `pthread_create` (`clone`), mutex/condition variables
(`futex`), `realpath`, `time`. The test program additionally uses `fork`,
`execv`, `dup2`, `waitpid`, `kill`, `alarm`, `mkdtemp`, `openat`, `mkdirat`,
`unlinkat`, `posix_openpt`/`ioctl(TIOCSWINSZ)`, `setsid`.

## 5. Coding conventions

* **C11 with POSIX/GNU extensions**: the Makefile passes `-std=c11`; every `.c`
  that needs POSIX or GNU functions starts with `#define _GNU_SOURCE` (all
  except `hash.c`, which uses only `open`/`read`/`close` and OpenSSL). Keep the build free of warnings under
  `-Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes -Wformat=2`.
  Do not silence a warning with a pragma or a cast; fix the cause.
* **Style**: 4-space indentation, K&R braces, `snake_case` functions,
  `CamelCase` typedefs, module prefix on public functions (`snap_`, `watch_`).
  Lines up to about 110 characters.
* **Paths**: build paths with `path_join()`, never with `snprintf("%s/%s")`.
  It returns -1 (`ENAMETOOLONG`) instead of silently truncating; callers skip
  the entry and print `... path too long` to stderr.
* **No shell**: never use `system`, `popen` or `exec` of a shell. Use the C/POSIX
  call directly (as `snap_list` does with `opendir`/`readdir`).
* **User input in names**: snapshot names go through `snap_name_ok` (no `/`,
  no control characters), so a name cannot point outside `snapshots/`.
* **Errors**: functions return 0 / -1 (or a count); the caller prints with
  `perror` or `fprintf(stderr, ...)`. `die()` is only for out-of-memory.
  Commands exit 0 on success and 1 on error (`check`: 1 also means "changed").
* **Memory**: every `snap_init` has a matching `snap_free`; every
  `snap_list` a `snap_list_free`. Check with valgrind (section 7).
* **Threads**: in watch.c the event queue and `g_done` are touched only under
  `q_mx`; the stop flag `g_stop` is a C11 atomic; the watch table, the pending
  directory move and the write-session table belong to the producer thread
  alone (they are set up before the threads start), and the consumer alone
  owns the log file and the burst window. In tui.c the event ring and the
  statistics are touched only under `mx`, and `watcher_done` is atomic. Never
  call ncurses from the watcher thread.

## 6. Build

    sudo apt install build-essential pkg-config libssl-dev libncurses-dev
    sudo apt install valgrind      # optional: memory and thread checks
    make          # ./filedna  (objects and .d files in build/)
    make test     # also builds build/test_filedna and runs it
    make clean    # removes build/ and ./filedna

Tested with Ubuntu 24.04, gcc 13.3, GNU Make 4.3, OpenSSL 3.0 (`libcrypto`)
and ncurses 6.4.

Compiler and library flags come from `pkg-config` (`libcrypto`, `ncurses`).
`-MMD -MP` makes the compiler write `build/*.d` dependency files so that
changing `filedna.h` rebuilds every object that includes it.

## 7. Testing

    make test

`tests/test_filedna.c` is a separate C program. For each check it starts
`./filedna` with `fork()` + `execv()` (no shell), sends stdout/stderr into
files with `dup2()`, and inspects exit status and output. Isolation and safety:

* all data lives in a fresh `mkdtemp()` directory under `$TMPDIR` (or `/tmp`),
  removed at the end (`FILEDNA_KEEP=1 make test` keeps it for debugging);
* the program always gets `-d <tempdir>/...`, so the user's `.filedna` is never touched;
* each run is limited with `alarm()` (20 s; 5 s for runs that used to hang);
  the whole suite with a 600 s alarm. A hung child is reported as a failure;
* no fixed sleeps around the watcher: `wait_for()` polls the output for the
  `Watching ...` line (printed once all watches exist) and for marker files
  created after the events under test (events are printed in kernel order,
  so seeing the marker proves the earlier events were handled).

The suite has five parts:

1. **Original 24 tests** (ported one to one from the former
   `tests/run_tests.sh`, same names and order): scan, SHA-256, snapshot, check
   (modified, deleted, created, permissions, exit code), diff, symlinks,
   snapshot listing, watch (protected alert, create, delete, new directories,
   burst), history filters, replay, report.
2. **Regression tests (32)**: snapshot listing without a shell (including a
   data directory name full of shell metacharacters), snapshot-name validation,
   invalid directories and arguments for every command, unreadable
   subdirectories, eight unusual file names (space, tab, newline, leading dash,
   quotes/`$()`, backslash, UTF-8, glob characters), and a directory tree deeper
   than `PATH_MAX`.
3. **Runtime reliability (27)**: SIGTERM/SIGINT shutdown, stop under load
   (every queued event printed and logged), a real `IN_Q_OVERFLOW` (the watcher
   is frozen with SIGSTOP while more events than `max_queued_events` are
   generated), directory rename / move out / move in / delete + recreate, data
   directory inside the watched folder, event-log header and legacy logs, and
   the TUI on a pseudo-terminal (all tabs at 80x24 and 60x20, errors in the
   status bar and not on stderr, `q` pressed before the watcher started,
   watcher failure).
4. **Integrity and alerts (11)**: one `MODIFY` per write session (51 writes),
   no false burst from one large write, protect lists with spaces, alert
   reasons in history, report and the TUI History tab, missing baseline,
   unreadable files in the current tree and in the snapshot, and a failed save
   (read-only snapshot directory) leaving the old baseline intact.
5. **Directory events and options (10)**: directory create / delete / rename /
   move out (alert) / move in, each reported exactly once, monitoring continuing
   under the new paths, the moved-out alert in history and replay, and
   malformed `-b` values rejected by `watch` and `tui`.

Memory and thread checks (optional, slower):

    valgrind --leak-check=full ./filedna -d /tmp/x scan src
    valgrind --tool=helgrind ./filedna -d /tmp/x watch /tmp/somedir
    # TUI: run it in a terminal under helgrind, change files, press q

To add a test: create the files with the helpers (`put`, `append`,
`mkdir_p`), run `fdna("command", args...)`, then `check("name", condition)`
using `out`, `err` and `status`.

## 8. Known limitations

* Paths longer than `PATH_MAX` (4096 bytes) are skipped with a warning, not tracked.
* Only regular files and symlinks are fingerprinted; FIFOs, sockets and devices are skipped.
* After a queue overflow the individual lost events cannot be recovered; only
  the gap itself is recorded (use `check` / a snapshot to see what changed).
* A directory moved out of the tree is detected when the next event arrives
  or after a quiet 500 ms `poll()` timeout; writes inside it in that window are
  still reported (with its old path).
* File renames are logged as separate `RENAME_FROM` / `RENAME_TO` events; the
  cookie is used for directory bookkeeping only.
* Writes are reported once per write session: a process that keeps a file open
  and writes to it repeatedly produces one `MODIFY` until it closes the file
  (other writers to the same file during that session are folded into it).
  `MODIFY` means "written", not "content differs"; use `check` to confirm a
  content change by hash.
* A directory that cannot be opened is skipped with a warning, so `check`
  lists its files as deleted (the check still fails, it does not pass as OK).
* Files and subdirectories created inside a new directory before its watch is
  added (e.g. `mkdir -p a/b/c` in one go) can be missed; `check` shows them.
* A directory moved in from outside is reported as one `RENAME_TO dir/`; the
  files it brings are not listed individually.
* The event log does not record the monitored root: use one data directory
  (`-d`) per monitored folder, or `history`/`report` mix both folders.
* `diff` exits 0 even when the snapshots differ (it is a report); `check`
  exits 1 on any difference.
* `watch_run_ex` is meant to run once per process (the TUI and `watch` both do).
* Messages longer than the status bar are cut; only the last line of a burst of
  error output is shown.
* `scan_log` re-reads the whole event log at start-up to find the next event id
  (fine for course-sized logs).
* Event times have one-second resolution.
* Display output (`check`, `history`) prints names as they are; a name with a
  newline is shown across two lines (the stored data is escaped correctly).

## 9. Repository layout and AI tooling

```
Makefile            build, test, clean
README.md           user documentation
LICENSE             MIT
docs/               DEVELOPMENT.md (this guide), DEMO.md (presenter walkthrough)
src/                the program (8 files)
tests/              test_filedna.c (the test program)
```

Everything in the repository is C, the Makefile or Markdown. Build output
(`build/`, `./filedna`), runtime data (`.filedna/`, `*.snap`, `events.log`,
`filedna-report.txt`) and kept test directories are git-ignored. An unrelated
web-app starter that used to sit at the development repository's root was
removed before this release. The full development history is in
[caesar-ctrl-v/file-dna](https://github.com/caesar-ctrl-v/file-dna).

`AGENTS.md`, if present, holds local instructions for AI coding assistants. It
is git-ignored and is not part of the deliverable, like personal settings such
as `.claude/settings.local.json`.

**Academic disclosure.** AI tools were used in developing this project. What is
known from the development history, and what the team still has to confirm, is listed
in the README section "Use of AI tools". Every team member should be able to
explain any part of the code; this guide is meant to make that possible.
