# FileDNA — Know what changed. Understand when.

ELEC462 System Programming, Kyungpook National University — Team 11:
Aruzhan Urkimbayeva, Kaisar Kyilau, Zhumadil Ryskul

FileDNA is a file integrity monitor and forensic investigation tool for Linux, written in C11.
It fingerprints a folder with SHA-256, watches it live with inotify, raises alerts for suspicious
activity, records every event, and lets you compare points in time and replay incidents.

## Features

| # | Feature | Command(s) / TUI tab |
|---|---|---|
| 1 | Recursive directory scanning (regular files and symlinks, never following links) | `scan`, `snapshot` |
| 2 | SHA-256 integrity verification against a saved baseline | `check`, TUI *Integrity* and *Files* |
| 3 | Real-time monitoring of files and directories (inotify, two threads) | `watch`, TUI *Live* |
| 4 | Suspicious-activity alerts: protected files, bursts, evidence gaps, directories moved out | `watch -p -b`, TUI *Live* |
| 5 | Event history with filters by file, type, time and alerts | `history`, TUI *History* |
| 6 | Time Machine: compare any two snapshots | `snapshots`, `diff`, TUI *Time Machine* |
| 7 | Incident Replay and forensic reports | `replay`, `report`, TUI *History* (Enter) and `r` |

## Requirements and build

Tested on Ubuntu 24.04 (gcc 13.3, GNU Make 4.3, OpenSSL 3.0, ncurses 6.4). Linux only (inotify);
on Windows use WSL 2.

    sudo apt install build-essential pkg-config libssl-dev libncurses-dev
    make            # builds ./filedna (objects in build/), no warnings
    make test       # builds and runs the automated test suite (104 tests)
    make clean      # removes build/ and ./filedna

Optional for memory and thread checks: `sudo apt install valgrind`.

Further documentation: [`docs/DEVELOPMENT.md`](docs/DEVELOPMENT.md) (architecture, system calls,
conventions, testing, limitations) and [`docs/DEMO.md`](docs/DEMO.md) (presenter walkthrough).

## Commands

    ./filedna [-d DATADIR] <command> [args]

| Command | What it does |
|---|---|
| `scan <dir>` | Recursively list files: SHA-256, permissions, size, mtime |
| `snapshot <dir> [name]` | Save a snapshot (default name `baseline`) |
| `snapshots` | List saved snapshots |
| `check <dir> [name]` | Compare the folder with a snapshot (modified / deleted / created / permissions / unreadable); exit code 1 if anything differs |
| `diff <A> <B>` | **Time Machine**: compare two saved snapshots. A report: exit code 0 even if they differ (use `check` for pass/fail) |
| `watch <dir> [-p globs] [-b N:SECS]` | Live monitor; `-p` protected-file globs (e.g. `'*.c, secret.*'`), `-b` burst rule (default `10:5`; N >= 2, SECS >= 1) |
| `tui <dir> [-p globs] [-b N:SECS]` | Full-screen terminal interface (same options) |
| `history [-f text] [-t TYPE] [-s secs]` | Search recorded events by file name, event type or age |
| `replay <id> [secs]` | **Incident Replay**: every event within `secs` (default 30) of event `id` |
| `report <dir> <file> [name]` | Write an incident report: integrity check against snapshot `name` (default `baseline`) plus all recorded alerts |

`-d DATADIR` (before the command) chooses where snapshots and the event log are kept; default
`./.filedna`. The event log does not record which folder an event came from, so **use a separate data
directory for each monitored folder**; otherwise `history`, `replay` and the alert list of `report`
mix both folders.

Event types: `CREATE`, `MODIFY`, `DELETE`, `RENAME_FROM`, `RENAME_TO`, `ATTRIB`, plus `BURST` and
`OVERFLOW`. Directory events carry a trailing `/` (`CREATE sub/`).

## Terminal interface (`tui`)

Five tabs: **1 Live**, **2 Integrity**, **3 Files**, **4 Time Machine**, **5 History**.
Needs a terminal of at least 60x20 (tab names are shortened below 73 columns).

| Keys | Where | Action |
|---|---|---|
| `1`-`5`, Left/Right | everywhere | switch tab |
| Tab | everywhere except Time Machine | next tab |
| Up/Down or `j`/`k`, PgUp/PgDn, Home/End or `g`/`G` | lists | move the selection |
| `b` | everywhere | save the current folder as the `baseline` snapshot (replaces the old one) |
| `?` / `q` | everywhere | help / quit |
| `f`, `a` | Live | follow newest events (scrolling turns it off); alerts only |
| Enter | Live | details of the selected event |
| `c`, `r`, `s` | Live | check now (opens Integrity); write `./filedna-report.txt`; take a snapshot |
| `c`, `r` | Integrity | re-check against the baseline; write `./filedna-report.txt` |
| `c`, `r`, Enter | Files | changed files only; rescan; fingerprints of the selected file |
| Space, `x`, `s`, Tab | Time Machine | mark snapshot A then B; clear marks; take a snapshot; switch between list and comparison |
| `/`, `t`, `a`, `l` | History | search file name; cycle event type; alerts only; reload |
| Enter | History | Incident Replay around the selected event |

The Live tab also shows statistics (events per type, a 30-second activity chart, most active files).
Errors are shown in the status bar instead of corrupting the screen.

## How it works

    src/main.c      command-line parsing and dispatch
    src/hash.c      SHA-256 of a file or buffer (OpenSSL EVP)
    src/snapshot.c  recursive scan, snapshot save/load/list, diff engine
    src/watch.c     inotify watcher: producer thread + consumer thread, alert rules, event log
    src/history.c   event search, incident replay, report, alert reasons
    src/tui.c       ncurses interface (main thread) on top of the same functions
    src/util.c      paths, data directory, time formatting, field escaping

**Threads.** The producer thread waits with `poll()` on the inotify descriptor and a self-pipe, and
pushes events into a bounded ring buffer (1024 entries) guarded by a mutex and two condition variables
(`q_not_empty`, `q_not_full`). The consumer thread pops events, applies the alert rules, appends to
`events.log` and prints them (or passes them to the TUI). SIGINT/SIGTERM set a C11 atomic stop flag
and write to the self-pipe, so the watcher stops at once and still logs every queued event. In the
TUI, the UI runs in the main thread and shares its event list with the watcher under a second mutex.

**Alert rules.**
- *Protected file*: the file name or path matches a glob from `-p`.
- *Burst*: N events within SECS seconds (default 10 within 5).
- *Evidence gap*: the kernel's event queue overflowed and events were lost; an `OVERFLOW` event is
  recorded and the folder is rescanned so every directory stays watched.
- *Directory moved out*: a directory moved out of the monitored folder (`RENAME_FROM dir/`), because
  its files leave without any per-file event.

`history`, `replay`, `report` and the TUI show the reason after each alert, e.g.
`[ALERT] protected file`. A write is reported as one `MODIFY` per write session (first write until
the file is closed), so copying a large file gives one event and no false burst.

**Baseline verification.** `check` compares SHA-256 fingerprints, permissions and file type with a
saved snapshot. A file that cannot be read is reported as `? UNREADABLE` (content not verified), never
as deleted or OK. Snapshots are written to a temporary file and renamed into place, so a failed save
keeps the old baseline; FileDNA never replaces a baseline on its own.

**Data files.** Snapshot: `#filedna 2` header, then `hash path size mode mtime kind` per line. Event
log: `#filedna-log 2` header, then `id epoch TYPE path alert` per line (older logs are still read).
Paths are escaped (`\\`, `\t`, `\n`, `\r`), so any file name round-trips. The data directory is never
monitored or scanned, even when it lies inside the watched folder.

## System calls

19 system calls are called directly: `open`, `read`, `write`, `close`, `lstat`, `stat`, `readlink`,
`mkdir`, `fsync`, `rename`, `unlink`, `pipe2`, `dup`, `dup2`, `inotify_init1`, `inotify_add_watch`,
`inotify_rm_watch`, `poll`, `sigaction`. Library functions used on top of the kernel include
`opendir`/`readdir`, `realpath`, POSIX threads (`pthread_create`, mutex, condition variables) and C11
atomics. Libraries: OpenSSL `libcrypto` (SHA-256) and ncurses. Details and locations:
[`docs/DEVELOPMENT.md`](docs/DEVELOPMENT.md#4-system-calls-used-directly).

## Testing

`make test` runs `tests/test_filedna.c`, a C program that starts `./filedna` with `fork()`/`execv()`
(no shell) in a private `mkdtemp()` directory, with a timeout on every run. 104 tests in five parts:
the original 24 feature tests, regression tests (unusual names, over-long paths, invalid input),
runtime reliability (shutdown, queue overflow, directory renames, the TUI on a pseudo-terminal),
integrity and alerts, and directory events and option checking. The watcher and TUI were also checked
with valgrind memcheck and helgrind (no errors). See [`docs/DEVELOPMENT.md`](docs/DEVELOPMENT.md#7-testing).

## Demo

Full presenter walkthrough: [`docs/DEMO.md`](docs/DEMO.md). Short version:

    ./filedna snapshot testdir                  # save a baseline
    ./filedna watch testdir -p '*.c'            # watch live; change files from another terminal, Ctrl+C
    ./filedna check testdir                     # compare with the baseline (exit 1 if changed)
    ./filedna snapshot testdir after && ./filedna diff baseline after
    ./filedna history -t MODIFY && ./filedna replay 1
    ./filedna report testdir report.txt

## Limitations

- Regular files and symbolic links are tracked (a link by its target text); other file types are skipped.
- Paths longer than 4096 bytes are skipped with a "path too long" warning.
- Events lost in a kernel queue overflow cannot be listed individually; the gap is recorded (use `check`).
- A file rename is logged as two events (`RENAME_FROM`, `RENAME_TO`).
- Several writes through one open file are one `MODIFY`; `MODIFY` means "written" (`check` confirms content by hash).
- A directory moved in is one `RENAME_TO dir/`; files created inside a brand-new directory before its
  watch exists (e.g. `mkdir -p a/b/c`) can be missed. `check` shows both.
- A directory that cannot be opened is skipped, so `check` lists its files as deleted (the check fails).
- Event times have one-second resolution.

Full list: [`docs/DEVELOPMENT.md`](docs/DEVELOPMENT.md#8-known-limitations).

## Team 11

> **Pending team verification.** The role split below was written as an assumption (by name order)
> and has not been confirmed by the team. Each member must confirm or correct their own entry before
> submission.

- Aruzhan Urkimbayeva: scanner, SHA-256, snapshots, Time Machine (`hash.c`, `snapshot.c`) — *unconfirmed*
- Kaisar Kyilau: inotify watcher, event queue, concurrency, alerts (`watch.c`) — *unconfirmed*
- Zhumadil Ryskul: CLI and terminal interface, history, reports, integration (`main.c`, `history.c`, `tui.c`) — *unconfirmed*

## Use of AI tools

> **Pending team verification.** This section must be completed and confirmed by the team according
> to the ELEC462 rules on AI tools before submission.

This repository holds the final release as one commit. The full development history, with every
commit and its author, is kept in the development repository
[caesar-ctrl-v/file-dna](https://github.com/caesar-ctrl-v/file-dna). What is known from that history:

- The reliability, security, test and documentation work (development commits `286b027`, `3191ec2`,
  `f1e31f5`, `5be4a9f`, `c0fb7b2`, merged in pull request #6) was developed with the help of an AI
  coding assistant (Claude Code); each of those commits records it as co-author.
- Earlier commits that added the terminal interface, the original demo script and tests, the Files
  tab and symlink tracking (`0b31aa2`, `211f96e`, `c165a3f`, `e902485`) are authored by "BAZE Code".
  *To be confirmed by the team: what this tool is and which parts it produced.*
- The original C sources were added in an upload commit (`a59871b`, "Add files via upload"). *To be
  confirmed by the team: who wrote them and whether AI tools were used.*
- The release commit in this repository was published by a team member; it adds no new code.

Every team member should be able to explain any part of the code; `docs/DEVELOPMENT.md` is written
for that purpose.

## License

MIT — see [`LICENSE`](LICENSE).
