#!/bin/sh
# The whole desktop CI lane (tools/preflight.sh) on one commit, with the
# verdict kept so the push hook can read it.
#
#   sh tools/fullcheck.sh <commit>            # run it now and wait
#   sh tools/fullcheck.sh --start <commit>    # what the hooks call: --notify, detached
#   sh tools/fullcheck.sh --notify <commit>   # run it, then post a Mac notification
#   sh tools/fullcheck.sh --status <commit>   # ok, fail, none, queued, or running <minutes>
#
# It runs on a clean checkout of the commit, never the working tree, in its
# own scratch, so it cannot be swayed by work in progress or collide with a
# walk somebody else started. The verdict lives in
# <git common dir>/fullcheck/<sha>.ok or <sha>.fail (the failed step names),
# with the failed steps' logs in <sha>.logs/.
#
# One run at a time, and a run is never stopped: when sessions commit every
# few minutes, stopping the older run for each new commit meant no run ever
# finished (2026-12-03). A commit made while a run is going waits in
# <sha>/next instead, newest wins, and the run takes it up when it is done.
set -u
# The whole body is one block, so sh reads all of it before running any of it.
# sh reads a script as it runs, so a run that waits half an hour and then reads
# on from its old byte offset in a file somebody edited meanwhile runs whatever
# lies there. On 2026-12-05 an edit to this file during the run on 6bc66f51
# ended that run with no verdict. Replace it with a rename, not in place, and a
# run still going keeps the copy it started with.
{
unset GIT_DIR GIT_INDEX_FILE GIT_WORK_TREE
NOTIFY=0; STATUS=0; START=0
case "${1:-}" in
    --notify) NOTIFY=1; shift ;;
    --status) STATUS=1; shift ;;
    --start) START=1; shift ;;
esac
TOP=$(git rev-parse --show-toplevel) || exit 2
cd "$TOP" || exit 2

# --start: run --notify fully cut loose from whoever called, its own session
# with every descriptor closed. A plain `nohup ... &` stayed in the caller's
# process group and kept descriptors past 2, so a commit run from a tool that
# waits on those (a captured shell) hung until the half hour lane ended.
if [ "$START" = 1 ]; then
    exec python3 -c 'import os, sys
if os.fork():
    sys.exit(0)
os.setsid()
fd = os.open(os.devnull, os.O_RDWR)
for i in (0, 1, 2):
    os.dup2(fd, i)
os.closerange(3, 1024)
os.execvp("sh", ["sh", sys.argv[1], "--notify", sys.argv[2]])' "$TOP/tools/fullcheck.sh" "${1:-HEAD}"
fi
SHA=$(git rev-parse --verify "${1:-HEAD}^{commit}") || exit 2
SHORT=$(git rev-parse --short "$SHA")
DIR="$(git rev-parse --path-format=absolute --git-common-dir)/fullcheck"
mkdir -p "$DIR"
LOCK="$DIR/running"

alive() { [ -f "$LOCK" ] && kill -0 "$(cut -d' ' -f1 "$LOCK")" 2>/dev/null; }

if [ "$STATUS" = 1 ]; then
    if [ -f "$DIR/$SHA.ok" ]; then echo ok
    elif [ -f "$DIR/$SHA.fail" ]; then echo fail
    elif alive && [ "$(cut -d' ' -f2 "$LOCK")" = "$SHA" ]; then
        start=$(cut -d' ' -f3 "$LOCK"); [ -n "$start" ] || start=$(date +%s)
        echo "running $(( ($(date +%s) - start) / 60 ))"
    elif [ "$(cat "$DIR/next" 2>/dev/null)" = "$SHA" ]; then echo queued
    else echo none
    fi
    exit 0
fi
[ -f "$DIR/$SHA.ok" ] && { echo "fullcheck: $SHORT already passed"; exit 0; }
[ -f "$DIR/$SHA.fail" ] && { echo "fullcheck: $SHORT already failed:"; sed 's/^/  /' "$DIR/$SHA.fail"; exit 1; }

# Docs only: when everything this commit changed since the nearest commit
# that passed the whole lane is a docs page (README.md, docs/*.html,
# docs/*.md), the code under test is that passed commit's, byte for byte. So
# only the checks that read files run (about a minute), beside any long run
# rather than queued behind it, and a pass is recorded like any other.
docs_only() {
    files=$(git diff --name-only "$1" "$2") || return 1
    [ -n "$files" ] || return 1
    printf '%s\n' "$files" | grep -qvE '^(README\.md|docs/[^/]+\.(html|md))$'
    [ $? -eq 1 ]                 # 1 is nothing else, more is a grep that failed
}
BASE=""; c=$SHA; i=0
while [ "$i" -lt 50 ]; do
    c=$(git rev-parse -q --verify "$c^1") || break
    [ -f "$DIR/$c.ok" ] && { BASE=$c; break; }
    i=$((i + 1))
done
if [ -n "$BASE" ] && docs_only "$BASE" "$SHA"; then
    T=$(mktemp -d "${TMPDIR:-/tmp}/kiss-fullcheck.XXXXXX")
    trap 'rm -rf "$T"; git -C "$TOP" worktree prune' EXIT
    trap 'exit 130' INT TERM
    git worktree add -q --detach "$T/tree" "$SHA" || exit 2
    # the same borrowed LVGL the full run links in below; two checks read it
    [ -d "$TOP/managed_components" ] && ln -s "$TOP/managed_components" "$T/tree/managed_components"
    (cd "$T/tree" && PF_STATIC_ONLY=1 KISS_SIM_TMP="$T/sim" bash tools/preflight.sh -q) \
        > "$T/out" 2>&1
    RC=$?
    BS=$(git rev-parse --short "$BASE")
    if [ "$RC" = 0 ]; then
        { echo "docs only since $BASE, which passed the whole lane:"; cat "$T/out"; } > "$DIR/$SHA.ok"
        echo "fullcheck: $SHORT changes only docs since $BS and passes the docs checks"
        [ "$NOTIFY" = 1 ] && osascript -e "display notification \"Commit $SHORT passed the docs checks. It can be pushed.\" with title \"kiss-signer\"" >/dev/null 2>&1
        exit 0
    fi
    grep -E ' FAILED$' "$T/out" | sed -E 's/^ +//; s/ +FAILED$//' | awk '!seen[$0]++' > "$DIR/$SHA.fail"
    [ -s "$DIR/$SHA.fail" ] || echo "the docs checks stopped before they finished" > "$DIR/$SHA.fail"
    mkdir -p "$DIR/$SHA.logs"; cp "$T/out" "$DIR/$SHA.logs/preflight.txt"
    cp "$T"/sim/preflight-logs/*.log "$DIR/$SHA.logs/" 2>/dev/null
    echo "fullcheck: $SHORT (docs only since $BS) fails:"; sed 's/^/  /' "$DIR/$SHA.fail"
    echo "Logs: $DIR/$SHA.logs"
    [ "$NOTIFY" = 1 ] && osascript -e "display notification \"Commit $SHORT fails the docs checks. It will not push until fixed.\" with title \"kiss-signer\" sound name \"Basso\"" >/dev/null 2>&1
    exit 1
fi

# A run for this same commit is already going: wait for its verdict.
if alive && [ "$(cut -d' ' -f2 "$LOCK")" = "$SHA" ]; then
    [ "$NOTIFY" = 1 ] && exit 0
    echo "fullcheck: waiting for the run already checking $SHORT"
    while alive; do sleep 5; done
    exec sh "$0" "$SHA"
fi
# Another commit's run is going: wait in line behind it, newest wins. A commit
# the running one was built on needs no run of its own: only the tip is pushed,
# and on 2026-12-05 the queue checked df69e92b for ten minutes after its child
# 1728f627 had been checked with it inside.
if alive; then
    RUNNING=$(cut -d' ' -f2 "$LOCK")
    if git merge-base --is-ancestor "$SHA" "$RUNNING" 2>/dev/null; then
        [ "$(cat "$DIR/next" 2>/dev/null)" = "$SHA" ] && rm -f "$DIR/next"
        echo "fullcheck: $SHORT is inside the run on $(git rev-parse --short "$RUNNING"); the push checks that one"
        exit 0
    fi
    echo "$SHA" > "$DIR/next"
    echo "fullcheck: $SHORT will run after the check on $(git rev-parse --short "$(cut -d' ' -f2 "$LOCK")") finishes"
    exit 0
fi

T=$(mktemp -d "${TMPDIR:-/tmp}/kiss-fullcheck.XXXXXX")
PID=""
cleanup() {
    # Only our own lock: a newer run that stopped this one has written its
    # own by now, and deleting it would let a third run start beside it.
    [ -n "$PID" ] && [ "$(cut -d' ' -f1 "$LOCK" 2>/dev/null)" = "$PID" ] && rm -f "$LOCK"
    rm -rf "$T"
    git -C "$TOP" worktree prune
}
trap cleanup EXIT
trap 'exit 130' INT TERM
# Done: give up the lock, then take up the commit that waited, if any.
finish() {
    cleanup; trap - EXIT
    if [ -f "$DIR/next" ]; then
        n=$(cat "$DIR/next"); rm -f "$DIR/next"
        if [ ! -f "$DIR/$n.ok" ] && [ ! -f "$DIR/$n.fail" ] \
           && { [ "$n" = "$SHA" ] \
                || ! git merge-base --is-ancestor "$n" "$SHA" 2>/dev/null; }; then
            sh "$TOP/tools/fullcheck.sh" --start "$n"
        fi
    fi
    exit "$1"
}
git worktree add -q --detach "$T/tree" "$SHA" || exit 2
# managed_components/ (LVGL and the board drivers) is gitignored and filled
# by a device build, so a clean checkout has none and every sim build dies on
# it; CI fetches it in its own step. Borrow this checkout's copy, read only.
[ -d "$TOP/managed_components" ] && ln -s "$TOP/managed_components" "$T/tree/managed_components"

# Its own process group, so a newer commit can stop the whole tree of builds
# and walks with one signal. macOS has no setsid command; python3 has setsid.
python3 -c 'import os, sys; os.setsid(); os.execvp(sys.argv[1], sys.argv[1:])' \
    sh -c 'cd "$1" && KISS_SIM_TMP="$2" exec bash tools/preflight.sh -q' \
    _ "$T/tree" "$T/sim" > "$T/out" 2>&1 &
PID=$!
echo "$PID $SHA $(date +%s)" > "$LOCK"
STARTED=$(date '+%Y-%m-%d %H:%M:%S')
wait "$PID"
RC=$?

# A Mac that slept during the run: no verdict, and the same commit again. With
# the lid shut a run moves only in the few seconds of each dark wake, every 15
# minutes, and a walk that spans a sleep saves its first frames hours before
# its last, so the tap gate calls them stale. On 2026-12-05 the run on 1728f627
# took from 03:52 to 05:05 that way and failed on frames "49 min behind". A
# pass made through a sleep stands: sleep only ever fakes a failure.
if [ "$RC" != 0 ] && pmset -g log 2>/dev/null \
        | awk -v s="$STARTED" '$1 ~ /^2[0-9][0-9][0-9]-/ && $1 " " $2 >= s \
              && $4 == "Sleep" { found = 1 } END { exit !found }'; then
    echo "fullcheck: the Mac slept during the run on $SHORT; it runs again"
    [ -f "$DIR/next" ] || echo "$SHA" > "$DIR/next"
    if [ "$NOTIFY" = 1 ]; then
        osascript -e "display notification \"The Mac slept during the check on $SHORT. It runs again.\" with title \"kiss-signer\"" >/dev/null 2>&1
    fi
    finish 2
fi

# -q prints each failure as it happens and again in the closing table.
FAILS=$(grep -E ' FAILED$' "$T/out" | sed -E 's/^ +//; s/ +FAILED$//' | awk '!seen[$0]++')
if [ "$RC" = 0 ]; then
    cp "$T/out" "$DIR/$SHA.ok"
    echo "fullcheck: $SHORT passes the whole desktop CI lane"
    if [ "$NOTIFY" = 1 ]; then
        osascript -e "display notification \"Commit $SHORT passed the full desktop CI check. It can be pushed.\" with title \"kiss-signer\"" >/dev/null 2>&1
    fi
    finish 0
fi
# Stopped by a newer commit, or killed: no verdict, nothing kept.
if [ -z "$FAILS" ]; then
    echo "fullcheck: the run for $SHORT stopped before it finished"
    finish 2
fi
printf '%s\n' "$FAILS" > "$DIR/$SHA.fail"
mkdir -p "$DIR/$SHA.logs"
cp "$T/out" "$DIR/$SHA.logs/preflight.txt"
cp "$T"/sim/preflight-logs/*.log "$DIR/$SHA.logs/" 2>/dev/null
N=$(printf '%s\n' "$FAILS" | wc -l | tr -d ' ')
echo "fullcheck: $SHORT fails $N desktop CI step(s):"
printf '%s\n' "$FAILS" | sed 's/^/  /'
echo "Logs: $DIR/$SHA.logs"
if [ "$NOTIFY" = 1 ]; then
    osascript -e "display notification \"Commit $SHORT fails $N desktop CI step(s). It will not push until fixed.\" with title \"kiss-signer\" sound name \"Basso\"" >/dev/null 2>&1
fi
finish 1
}; exit
