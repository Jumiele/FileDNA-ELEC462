# FileDNA live demonstration walkthrough

A seven-step story typed by the presenter (the course does not allow shell
scripts, so there is no demo script), so every step can be explained while it
runs. It takes about five minutes and shows all seven features.

Everything happens in a throw-away folder under `/tmp`; nothing in the
repository is changed. Build first, in the repository root:

    make

Use two terminals, **A** (FileDNA) and **B** (the "attacker"). In both:

    export DEMO=/tmp/filedna-demo
    alias fd="$PWD/filedna -d $DEMO/data"     # terminal A only

## 0. Prepare a small project folder (terminal B)

    mkdir -p $DEMO/project
    echo 'int main(){return 0;}' > $DEMO/project/main.c
    echo 'my notes'              > $DEMO/project/notes.txt
    echo 'a,b,c'                 > $DEMO/project/data.csv

## 1. Save a baseline: snapshot A (terminal A)

    fd snapshot $DEMO/project baseline
    fd scan $DEMO/project

Talking points: recursive walk with `opendir`/`readdir` + `lstat`; each file is
hashed with SHA-256 (OpenSSL EVP) in 64 KB `read()` chunks; symlinks are recorded,
never followed.

## 2. Start live monitoring with `main.c` protected (terminal A)

    fd watch $DEMO/project -p '*.c' -b 5:5

Or the full-screen interface (same engine, five tabs):

    fd tui $DEMO/project -p '*.c' -b 5:5

In the TUI the later steps are keys: `2` Integrity (`c` re-check), `4` Time
Machine (`s` snapshot, Space to mark A and B), `5` History (Enter = Incident
Replay), `r` report, `?` help (full key list in the README).

Talking points: one inotify watch per directory; a producer thread waits with
`poll()` and pushes events into a bounded queue (mutex + two condition
variables); a consumer thread applies the alert rules and appends to the log.

## 3. Tamper with the folder (terminal B)

    echo '/* tampered */' >> $DEMO/project/main.c
    rm $DEMO/project/data.csv
    echo hello > $DEMO/project/new.txt
    mkdir $DEMO/project/sub
    for i in 1 2 3; do echo $i > $DEMO/project/sub/f$i.txt; done

Terminal A shows each event live: the change to `main.c` is marked
`[ALERT: protected file]`, `CREATE sub/` appears and the new directory is
watched automatically, so its files appear too, and the burst rule (5 events
within 5 s) raises a `BURST` alert.

Optional: move a directory out of the watched folder (terminal B):

    mkdir $DEMO/project/keep && echo x > $DEMO/project/keep/k.c
    mv $DEMO/project/keep $DEMO/        # out of the watched folder

Terminal A shows `RENAME_FROM keep/   [ALERT: directory left the monitored tree]`.
Stop the watcher with **Ctrl+C** (or `q` in the TUI).

Note: a file write is reported once per write session (first write until the
file is closed), so several writes through one open file show as one `MODIFY`.

## 4. Integrity check against the baseline (terminal A)

    fd check $DEMO/project ; echo "exit code: $?"

Shows `MODIFIED main.c`, `DELETED data.csv`, `CREATED new.txt` and the `sub/`
files, then `INTEGRITY: CHANGED` with exit code 1 (usable from other tools).

## 5. Time Machine: compare two points in time (terminal A)

    fd snapshot $DEMO/project later
    fd snapshots
    fd diff baseline later

`diff` is a report and exits 0 either way; `check` (step 4) is the pass/fail test.

## 6. Search the history and replay an incident (terminal A)

    fd history -t MODIFY
    fd history -f main.c
    fd replay 1 30

`replay` lists everything that happened within 30 s of event #1, with `>>`
marking the event itself and times relative to it (`+0s`, `+2s`, ...).

## 7. Export the incident report (terminal A)

    fd report $DEMO/project $DEMO/report.txt baseline
    less $DEMO/report.txt

## Clean up

    rm -rf /tmp/filedna-demo
    unalias fd
