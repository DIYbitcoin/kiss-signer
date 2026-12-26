#!/bin/bash
# Fuzz one target for a while on every core, keep what it learned, and save
# whatever broke a rule. What .github/workflows/weekly-fuzz.yml runs.
#
#   bash sim/fuzz/run.sh <target> <seconds> <corpus dir> <finds dir>
#
# The inputs are kept in <corpus dir>/<target>, which belongs to this script: it
# is made if missing, and a run whose merge is complete replaces it by the
# smallest set that reaches as much. The fuzzer only reads it. What it finds
# goes in a folder beside, which a run stopped by hand leaves. One run at a time
# for each target and <corpus dir>.
#
# This repo is public, and so are its CI logs. A find can be a hole nobody has
# fixed yet, so the log says only that there is one: the input and the full
# report go to <finds dir>, which the workflow encrypts before it uploads it.
# Exit code 0 means it ran and found nothing, 1 that something broke and
# <finds dir> has what could be saved of it, 2 that it could not start.
set -u
die() { echo "$1"; exit 2; }
[ $# -eq 4 ] || die "usage: run.sh <target> <seconds> <corpus dir> <finds dir>"
T="$1"; SECS="$2"
[[ "$SECS" =~ ^[1-9][0-9]*$ ]] && [ "$SECS" -ge 2 ] || die "seconds is a whole number, 2 or more"
CORES="${KISS_FUZZ_JOBS:-$(getconf _NPROCESSORS_ONLN)}"
[[ "$CORES" =~ ^[1-9][0-9]*$ ]] || die "KISS_FUZZ_JOBS is a whole number, 1 or more"
ROOT="${KISS_SIM_TMP:-/tmp}"
BIN="$ROOT/fuzz_$T"
HERE="$(cd "$(dirname "$0")" && pwd)"
[ -f "$BIN" ] && [ -x "$BIN" ] || die "no $BIN, run sim/fuzz/build.sh $T first"

# Full paths, so a slash at the end cannot change what is replaced.
lost=$(ls -d "${3%/}/$T".??????/old 2>/dev/null)
[ -d "$3/$T" ] || [ -z "$lost" ] || die "a run was stopped halfway through the swap, move $lost back to ${3%/}/$T"
folder() { mkdir -p "$1" 2>/dev/null && cd "$1" 2>/dev/null && [ -r . ] && [ -w . ] && pwd -P; }
[ ! -L "${3%/}/$T" ] || die "${3%/}/$T is a link, and could lead to another target's inputs"
CORPUS="$(folder "$3/$T")" || die "cannot use $3/$T for the inputs"
FINDS="$(folder "$4")" || die "cannot use $4 for the finds"
case "$FINDS/" in "$CORPUS"/*) die "the finds cannot go inside the inputs" ;; esac
# The merge starts the fuzzer again through a shell, with these paths unquoted,
# and keeps its own notes in TMPDIR.
case "$BIN$CORPUS$FINDS${TMPDIR:-/tmp}" in *[!A-Za-z0-9_./-]*) die "use folders whose names have no spaces or signs" ;; esac
# Every saved input is a file named by its SHA1. A folder with anything else in
# it is somebody's own, and this script replaces what it is given.
SHA=$(printf '[0-9a-f]%.0s' {1..40})
stray=$(find "$CORPUS" -mindepth 1 ! \( -type f -name "$SHA" \)) && [ -z "$stray" ] || die "$CORPUS holds more than saved inputs: ${stray%%$'\n'*}"
stray=$(ls -A "$FINDS") && [ -z "$stray" ] || die "$FINDS holds an earlier run's finds, move them first"
# Seeds and logs go in a new folder, so clearing up can only remove its own.
WORK=$(mktemp -d "$ROOT/fuzzwork-$T.XXXXXX") || die "cannot make a folder in $ROOT"
trap 'rm -rf "$WORK"' EXIT

case "$T" in
    psbt) MAX=6001 ;;
    camera) MAX=20003 ;;
    qr|files) MAX=16000 ;;
    *) MAX=6000 ;;
esac
FLAGS=(-max_len="$MAX" -timeout=20 -rss_limit_mb=3000 -use_value_profile=1 -artifact_prefix="$FINDS/$T-")

# Start from the inputs kept in the repo and the ones earlier runs found.
tar -xzf "$HERE/seeds.tgz" -C "$WORK" "$T" || die "no seeds for $T in seeds.tgz"
for f in "$WORK/$T"/*; do
    [ -s "$CORPUS/${f##*/}" ] || cp "$f" "$CORPUS/" || die "cannot copy the seeds to $CORPUS"
done
# How many files are in these folders. Fails if one could not be read.
count() ( set -o pipefail; find "$@" -type f | wc -l | tr -d ' ' )
before=$(count "$CORPUS") || die "cannot read $CORPUS"
NEXT=$(mktemp -d "$CORPUS.XXXXXX") && mkdir "$NEXT/found" "$NEXT/new" || die "cannot make a folder beside $CORPUS"

# A find ends the process that made it, so each core starts again until the
# time is up, and stops after five finds. Fails if anything broke, whether or
# not the report could be saved.
end=$(( $(date +%s) + SECS ))
work() {
    local n=0 left
    mkdir -p "$WORK/run-$1"
    while left=$(( end - $(date +%s) )); [ "$left" -gt 0 ] && [ "$n" -lt 5 ]; do
        KISS_SIM_TMP="$WORK/run-$1" "$BIN" "$NEXT/found" "$CORPUS" "${FLAGS[@]}" \
            -max_total_time="$left" -reload=30 > "$WORK/log-$1" 2>&1 && break
        n=$((n + 1))
        mv "$WORK/log-$1" "$FINDS/$T-report-$1-$n.txt"
    done
    [ "$n" -eq 0 ]
}
# Does every input in a folder hold what its name, a SHA1, says?
whole() {
    local sums
    sums=$(cd "$1" && find . -type f -exec sha1sum {} +) || return 1
    printf '%s\n' "$sums" | awk 'NF && "./" $1 != $2 { bad = 1 } END { exit bad }'
}
# Smallest set that still reaches everything, so the store does not grow. The
# old set goes only once the new one is in its place, and only when the merge
# is proven complete. The fuzzer calls it done even when a full disk kept it
# from writing, so its own totals have to agree: every input was run, all they
# reached is in the files it chose, and each of those files is there, holding
# what its name, a SHA1, says.
complete() {
    local log="$WORK/merge" ran files feats places all new
    ran=$(sed -n 's/^#\([0-9]*\)[[:space:]]*DONE *cov: \([0-9]*\) ft: \([0-9]*\) .*/\1 \2 \3/p' "$log")
    read -r files feats places < <(sed -n 's/^MERGE-OUTER: \([0-9]*\) new files with \([0-9]*\) new features added; \([0-9]*\) new coverage edges.*/\1 \2 \3/p' "$log")
    [ -n "$files" ] && [ "$files" -gt 0 ] || return 1
    all=$(count "$CORPUS" "$NEXT/found") && new=$(count "$NEXT/new") || return 1
    [ "$ran" = "$all $places $feats" ] && [ "$new" -eq "$files" ] && whole "$NEXT/new"
}
# The same flags as the fuzzing above, or what it kept a file for is lost here.
shrink() {
    # A full disk leaves empty files, which the merge skips without a word.
    find "$CORPUS" "$NEXT/found" -type f -empty -delete || return 1
    # An input found again would be counted twice and written once.
    local f
    for f in "$NEXT/found"/*; do
        cmp -s "$f" "$CORPUS/${f##*/}" && rm "$f"
    done
    KISS_SIM_TMP="$WORK/run-1" "$BIN" -merge=1 "${FLAGS[@]}" \
        "$NEXT/new" "$CORPUS" "$NEXT/found" > "$WORK/merge" 2>&1 &&
    complete && mv "$CORPUS" "$NEXT/old" || return 1
    mv "$NEXT/new" "$CORPUS" || { mv "$NEXT/old" "$CORPUS"; return 1; }
}

# What the shell itself says about a program that was killed stays out of the
# log too, so both run with their messages off.
broke=0
pids=()
for i in $(seq "$CORES"); do work "$i" 2>/dev/null & pids+=($!); done
for p in "${pids[@]}"; do wait "$p" 2>/dev/null || broke=1; done

# The last "#<count>" of every run, those that ended in a find included.
runs=0
for f in "$WORK"/log-* "$FINDS/$T"-report-*; do
    [ -f "$f" ] || continue
    n=$(sed -n 's/^#\([0-9][0-9]*\).*/\1/p' "$f" | tail -1)
    runs=$((runs + ${n:-0}))
done
had=$(count "$FINDS" 2>/dev/null) || broke=1
# An input that is not what its name says was cut short by a full disk.
whole "$NEXT/found" 2>/dev/null || broke=1
left=""
if ! shrink 2>/dev/null; then
    broke=1
    # Keep what was found beside the old set. -n leaves an input alone that is
    # already there, and what does not move stays in its folder.
    [ ! -d "$CORPUS" ] || find "$NEXT/found" -type f ! -empty -exec mv -n {} "$CORPUS/" \; 2>/dev/null
    left=$(find "$NEXT/found" -type f ! -empty 2>&1) || left="could not look"
fi
# A find made while shrinking does not fail the merge, so count them too.
now=$(count "$FINDS" 2>/dev/null) || broke=1
if [ "$now" != "$had" ] || [ "$broke" -ne 0 ]; then
    broke=1
    cp "$WORK/merge" "$FINDS/$T-report-merge.txt" 2>/dev/null
fi
# Only with a set of inputs back in its place and nothing left to move.
[ ! -d "$CORPUS" ] || [ -n "$left" ] || rm -rf "$NEXT"
reach=$(sed -n 's/.*cov: \([0-9]*\) .*/\1/p' "$WORK"/log-* "$FINDS/$T"-report-* 2>/dev/null | sort -n | tail -1)
after=$(count "$CORPUS" 2>/dev/null) || { broke=1; after=unknown; }
echo "$T: $runs inputs on $CORES cores, ${reach:-0} places in the code reached, inputs kept $before -> $after"

if [ "$runs" -eq 0 ]; then
    broke=1
    echo "no input was run" 2>/dev/null > "$FINDS/$T-report-idle.txt"
fi
saved=$(ls -A "$FINDS" 2>/dev/null) || broke=1
[ "$broke" -eq 0 ] && [ -z "$saved" ] && exit 0
found=$(printf '%s' "$saved" | grep -c -v -- '-report-')
if [ "$found" -gt 0 ]; then
    echo "$T: FOUND $found input(s) to look at. The details are in the encrypted artifact."
elif [ -n "$saved" ]; then
    echo "$T: the run failed with no input to show for it. Its report is in the encrypted artifact."
else
    echo "$T: the run failed and its report could not be saved."
fi
exit 1
