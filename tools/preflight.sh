#!/bin/bash
# Everything the desktop CI lane checks, in one command, before the push.
#
# WHY THIS EXISTS. sim/check_sd_psbts.sh compiles main/kiss_psbt.c. When
# 468aa2a6 moved the signature fingerprint onto cUR's streaming sha256,
# sim/build_test.sh gained the include and the source; check_sd_psbts.sh did
# not, and died on the header. It ran only in CI, so nobody working by hand
# could have hit it -- and it then sat red across THIRTEEN consecutive pushes,
# about ten hours, because a red CI is a thing somebody has to go and look at.
#
# The by-hand gate block is the working list and it is fifteen commands
# long. Fifteen commands is a list people run most of. This runs all of them
# plus the four the block never listed, which is exactly where the break was.
#
# It does NOT stop at the first failure. A run that quits early tells you about
# one thing and hides the rest, and the whole point is the summary at the end.
#
#   bash tools/preflight.sh              # everything
#   bash tools/preflight.sh -q           # only the failures, then the table
#   PF_STATIC_ONLY=1 bash tools/preflight.sh -q
#                                        # the checks that read files, no builds
#
# PF_STATIC_ONLY is what tools/fullcheck.sh runs for a commit that changes
# only the docs pages since a commit that passed everything: nothing it
# touched is compiled or walked, so the builds below would rerun 25 minutes
# of work on identical code.
#
# What it deliberately leaves out: the ESP-IDF container build, which needs
# docker and takes minutes, and the 21-locale sweeps, which the i18n
# rule says not to run while the screens are still moving. CI runs the container
# build in its own lane and that is the one to read after the push.
set -uo pipefail
cd "$(dirname "$0")/.."

QUIET=0
[ "${1:-}" = "-q" ] && QUIET=1

# Its own scratch, so this can run beside a walk somebody else started. The
# walk lock in main/kiss_simpath.h refuses two runs on one root, and that
# refusal is the failure this avoids rather than reports.
export KISS_SIM_TMP="${KISS_SIM_TMP:-/tmp/kiss-preflight-$$}"
mkdir -p "$KISS_SIM_TMP"
# The lanes below are the Guition's, whatever board the caller's shell had
# exported; every other board is run by name, in its own scratch, at the end.
export KISS_BOARD=guition

# Warnings are errors for everything this script builds. Every sim/build_*.sh
# is clean today and the desktop CI lane sets the same variable, so a warning
# that appears here is one somebody is about to push. sim/sim_tmp.sh says why
# it is opt in rather than always on.
export KISS_WERROR=1
LOGS="$KISS_SIM_TMP/preflight-logs"

# PREFLIGHT_LANGS -- which locales the three locale aware gates look at.
#
# Default en, because the i18n rule pins the daily lane to English
# while the screens are still moving. That rule names the cost it accepts:
# the full sweep catches real faults and they wait for the translation pass.
#
# The translation pass is now happening, so the wait is over for any locale
# that has landed, and this is how it gets checked as it lands rather than at
# the end:
#
#   PREFLIGHT_LANGS="tr vi" bash tools/preflight.sh    # the two just swept
#   PREFLIGHT_LANGS=all     bash tools/preflight.sh    # all 21, the slow one
#
# fit and osd take ONE locale each through SIM_LANG, so a list loops them; the
# walk takes the whole list at once because run_overlapcheck.sh parses it. For
# "all" every one of the three is left UNSET, which is what each of them reads
# as the full sweep -- not a list this file would have to keep in step with
# i18n/.
PREFLIGHT_LANGS="${PREFLIGHT_LANGS:-en}"
if [ "$PREFLIGHT_LANGS" = "all" ]; then
    PF_LANG_LIST=""
    for f in i18n/*.json; do
        b=$(basename "$f" .json)
        PF_LANG_LIST="$PF_LANG_LIST $b"
    done
    PF_SWEEP=1
else
    PF_LANG_LIST="$PREFLIGHT_LANGS"
    PF_SWEEP=0
    for b in $PF_LANG_LIST; do
        [ -f "i18n/$b.json" ] || { echo "preflight: no such locale: $b" >&2; exit 2; }
    done
fi

mkdir -p "$LOGS"

NAMES=()
RESULTS=()
FAILED=0
NOTED=0
N=0
STATIC_DONE=0

# A THIRD STATE, because two were not enough to describe what these scripts do.
#
# This table maps exit code to ok/FAILED, and a board's text fit or screen walk
# exits 0 while printing how many lines it cut. That is not a bug in the gate:
# those two are ADVISORY until their count is zero. But the table printed "ok"
# over them, so the run said nothing was wrong in the same breath as the gate
# saying something was.
#
# Reading the totals line does not catch this one. Only reading the gate's own
# output does, which is the thing a summary table exists to save somebody from.
#
# So a runner may name a pattern meaning "this passed, and it is still telling
# you something". It prints NOTE, it does not fail the run, and it is counted
# separately at the bottom, so the last line of a green run cannot quietly sit
# on top of a gate with something to say.
run() {
    local name="$1"
    local note_re=""
    if [ "$1" = "--note-if" ]; then note_re="$2"; name="$3"; shift 3
    else shift
    fi
    [ "${PF_STATIC_ONLY:-0}" = 1 ] && [ "$STATIC_DONE" = 1 ] && return 0
    N=$((N + 1))
    local log
    log="$LOGS/$(printf '%02d' "$N")-$(echo "$name" | tr ' /' '__').log"
    printf '  %-46s ' "$name"
    # A new bash does not inherit pipefail, and without it a test piped into
    # tee passes when it fails.
    if bash -o pipefail -c "$*" >"$log" 2>&1; then
        # Only grep's 1 is a log with nothing to say.
        if [ -n "$note_re" ] && { grep -qE "$note_re" "$log"; [ $? -ne 1 ]; }; then
            echo "NOTE"
            NAMES+=("$name"); RESULTS+=("NOTE")
            NOTED=$((NOTED + 1))
        else
            echo "ok"
            NAMES+=("$name"); RESULTS+=("ok")
        fi
    else
        echo "FAILED"
        NAMES+=("$name"); RESULTS+=("FAILED")
        FAILED=$((FAILED + 1))
        [ "$QUIET" = 1 ] && { echo "    --- $log"; tail -15 "$log" | sed 's/^/    /'; }
    fi
    [ "$QUIET" = 0 ] && tail -3 "$log" | sed 's/^/      /'
    return 0
}

echo
echo "preflight: scratch is $KISS_SIM_TMP"
echo

# --- does this file still cover the CI lane -------------------------------
# First, because every other line below is only worth what its coverage is.
run "this script still covers the CI lane" "CHECKPREFLIGHT_SELFTEST=1 python3 tools/check_preflight.py"

# --- the words and the keys, cheapest first ------------------------------
# gen_i18n.py has no --check: it WRITES. CI can regenerate and diff because its
# tree is disposable; this one is shared, and the first run of this script
# regenerated 444 lines of main/i18n_tables.c on top of somebody else's
# uncommitted i18n/it.json. So it restores what it wrote, and when i18n/ is
# already dirty it does not run at all -- the answer would be about their edit
# and not about the tree.
# The full sweep (PREFLIGHT_LANGS=all) is the release check, so it runs the
# generator strict: no line may still be falling back to English.
run "i18n generator is not stale" '
    changed=$(git status --porcelain -- i18n) || exit 1
    if [ -n "$changed" ]; then
        echo "i18n/ is dirty -- somebody is mid edit. Skipped rather than answered wrong."
        exit 0
    fi
    rc=0
    KISS_I18N_STRICT='"$PF_SWEEP"' python3 tools/gen_i18n.py || rc=1
    git diff --exit-code -- main/i18n_keys.h main/i18n_tables.c "tools/fonts/glyphs_*.txt" || rc=1
    git checkout -- main/i18n_keys.h main/i18n_tables.c "tools/fonts/glyphs_*.txt" 2>/dev/null || true
    exit $rc'
run "keys nothing references" "python3 tools/check_i18n_orphans.py"
run "the words on screen and in the docs" "python3 tools/check_vocab.py"
run "the docs name what the screen shows" "python3 tools/check_doc_labels.py --selftest && python3 tools/check_doc_labels.py"
run "a refusal with no words" "python3 tools/check_stop_reasons.py"
run "an icon with no glyph" "GLYPHCHECK_SELFTEST=1 python3 tools/check_glyphs.py"
run "the same, for the mono faces" "python3 tools/check_mono_glyphs.py"
# A STRING with no glyph, rather than an icon. It was named by the by-hand
# gate list and by nothing else, so when that list stopped being tracked it
# became a checker nothing ran -- which is the exact failure check_gates.py
# exists to catch, and it caught it.
run "a string with no glyph" "python3 tools/check_text_glyphs.py"
# A release with no entry, or one still carrying the drafted placeholder.
# The release notes are generated FROM this section, so a missing entry
# is caught at release time by make_release_notes dying -- which is late,
# and after the artifacts are built.
run "the changelog has this version" "python3 tools/make_changelog.py --check"
# ...and the notes generated FROM that entry, which are the body of the
# GitHub release and the copy inside the offline zip. An edit to the entry
# after a release leaves those published words describing something else.
run "the published notes match the changelog" \
    "python3 tools/make_release_notes.py --check"
# A translation that says more than its English. The screen gate can only
# see text that overflows something; a body twice as long as it should be,
# in a box big enough to hold it, is invisible to every other check here.
run "a translation that says too much" "I18NBLOAT_SELFTEST=1 python3 tools/check_i18n_bloat.py"
run "a checker nothing runs" "GATECHECK_SELFTEST=1 python3 tools/check_gates.py"
# A board test that names one board and lets every other fall into its #else:
# the way a third board silently gets the Guition's framebuffer map.
run "a board test that falls through" "python3 tools/check_board_switch.py --selftest"
# The lane this script claimed to cover and did not. It was absent because it
# read the FILESYSTEM and so passed on any machine with a component fetch on
# it, which made it a check nobody could fail locally and CI failed for six
# weeks. It asks git now, so it answers the same here as it does there.
run "every link in the docs points at something" \
    "python3 tools/check_links.py --selftest && python3 tools/check_links.py \
     && python3 tools/gen_boards.py --check"
run "a signature block the firmware would refuse" "python3 tools/check_sig_scheme.py --selftest"
run "a burned board called fresh" "python3 tools/check_efuse_fresh.py --selftest"
run "a release block that names what it never defined" \
    "python3 tools/check_release_lane.py --selftest"
run "a measurement before its layout" \
    "python3 tools/check_layout_reads.py --selftest && python3 tools/check_layout_reads.py"
run "the sim's LVGL config vs the device's" "LVCONF_SELFTEST=1 python3 tools/check_lv_conf.py"
run "the decisions index vs the comments" "python3 tools/gen_decisions.py --check"
run "the published wasm vs the tree" \
    "python3 tools/check_sim_fresh.py --selftest && python3 tools/check_sim_fresh.py"
run "installer artifacts vs VERSION" \
    "python3 tools/check_installer_version.py --selftest && python3 tools/check_installer_version.py"
# Both --check only: they read and report, they do not regenerate. That is the
# whole reason they can sit here rather than in the skip list.
run "every picture resolves to a frame" "python3 tools/gen_docs_shots.py --check"
run "the social card still shows this home screen" "python3 assets/generators/og_card.py --check"
run "baked art against the script that baked it" \
    "python3 tools/check_art_provenance.py --selftest && python3 tools/check_art_provenance.py"
run "the PQ vectors match their generator" "python3 tools/gen_pq_kat.py --check"
run "the offline installer packs what the page loads" "python3 tools/make_offline_zip.py --check"
STATIC_DONE=1

# --- the other boards -------------------------------------------------------
# The same screens on each other board's canvas. Every gate that measures
# geometry runs again with KISS_BOARD=<id>, in its own scratch so no two boards'
# binaries and frames ever meet (sim/sim_tmp.sh has the why). The list is the
# simulator's own, so a board it builds is a board preflight checks; the
# Guition is the lanes above. English only, like the wide push lane; the other
# locales are the nightly's. The unit tests run too: the gesture floors scale
# with the canvas and their tests prove the scaled numbers as well as the wide
# ones.
PF_BOARDS=$(sed -n 's/^KISS_SIM_BOARD_IDS="\(.*\)"$/\1/p' sim/sim_tmp.sh)
[ -n "$PF_BOARDS" ] || { echo "preflight: no KISS_SIM_BOARD_IDS in sim/sim_tmp.sh" >&2; exit 1; }
board_lane() {
    local B=$1
    BT="\$KISS_SIM_TMP/$B"
    WS="KISS_BOARD=$B KISS_SIM_TMP=\"$BT\""
    run "$B: unit tests" \
        "$WS bash sim/build_test.sh && $WS \"$BT/kisstest\""
    run "$B: signed QR raster and assembly" "$WS bash sim/test_qr_render.sh"
    # Advisory, like the walk below and for the same reason: the count is
    # printed and marked NOTE until it reads zero.
    run --note-if "English slot\(s\) fell" "$B: text fit (en, advisory)" \
        "$WS bash sim/build_fitcheck.sh \
         && ($WS FITCHECK_SELFTEST=1 SIM_LANG=en \"$BT/kissfit\" || true)"
    # The overlay text gate on the board's own lane, with its own strip widths
    # and subtitle rungs. Not advisory: a caption that overflows is one that
    # lies.
    run "$B: on-video overlay text (build)" "$WS bash sim/build_osdcheck.sh"
    run "$B: on-video overlay text (en)" "$WS SIM_LANG=en \"$BT/kissosd\""
    # ADVISORY, for now. The 3.5in's English count is not at zero yet: the walk
    # reaches every stop and every tap lands (the two lines below prove that and
    # do fail), but the overlap gate still lists what the smaller lanes cut or
    # stack. The count is printed and marked NOTE rather than hidden; the day it
    # reads zero on every board this line loses its "|| true" and the CI step
    # its continue-on-error, in one commit.
    # The builds sit OUTSIDE the "|| true": a walk that does not compile is a
    # failure, only its count is advisory.
    # The count line, not the header: "text overlap gate: 1 locales" opens every
    # run, so a bare [1-9] put a NOTE on a board with nothing to report. And any
    # FAILED line, because a walk that died counts zero findings and the
    # "|| true" below would otherwise pass it as clean.
    run --note-if "text overlap gate: [1-9][0-9]* findings|^FAILED" "$B: screen walk (en, advisory)" \
        "$WS bash sim/build_sim.sh && $WS bash sim/build_overlapcheck.sh \
         && ($WS OVERLAPCHECK_LANGS=en bash sim/run_overlapcheck.sh || true)"
    run "$B: screens no gate sees" "$WS SCREENCOVER_STRICT=1 python3 tools/check_screen_coverage.py"
    run "$B: the corner shortcut from a cold boot" \
        "for m in 1 2 3 4 5 6; do $WS SIM_LANG=en KISS_COLD_CORNER=\$m \
           \"$BT/fruitsim\" || exit 1; done"
    run "$B: a walk tap that hits nothing" \
        "$WS SIM_LANG=en \"$BT/fruitsim\" > \"$BT/sim_en.log\" \
         && $WS python3 tools/check_sim_taps.py"
}

# SIDE BY SIDE. Each lane is a row of single clang processes and walks on one
# core, and the boards share nothing but the source (one scratch root each, the
# reason above), so they run beside the Guition's lanes below instead of after
# them. One after another they were 17 of the full check's 25 minutes
# (2026-12-05, from the log times of a full run on a 6 core Mac). Nothing a lane
# runs reads the clock. Each lane writes its progress and its table to files,
# and they are read back in board order once the Guition's lanes are done, so
# the output reads as it did when they ran in line.
LANES="$KISS_SIM_TMP/preflight-lanes"
LANE_PIDS=""
if [ "${PF_STATIC_ONLY:-0}" != 1 ]; then
    mkdir -p "$LANES"
    # A background job of a script ignores Ctrl-C, so a stopped run takes its
    # lanes with it by hand: the whole process group, this script included.
    trap 'trap - INT TERM; kill 0' INT TERM
    for B in $PF_BOARDS; do
        [ "$B" = guition ] && continue
        (
            NAMES=(); RESULTS=(); FAILED=0; NOTED=0; N=0
            board_lane "$B"
            for i in "${!NAMES[@]}"; do
                printf '%s\t%s\n' "${NAMES[$i]}" "${RESULTS[$i]}"
            done > "$LANES/$B.table"
        ) > "$LANES/$B.out" 2>&1 &
        LANE_PIDS="$LANE_PIDS $!"
    done
fi


# --- the things that compile ---------------------------------------------
run "unit tests" "bash sim/build_test.sh && \"\$KISS_SIM_TMP/kisstest\""
run "signed QR raster and assembly" "bash sim/test_qr_render.sh"

# NOT in the by-hand gate block until now, and the reason this file exists: it
# compiles main/kiss_psbt.c with its own include list, which is what drifted.
run "SD PSBT fixtures reach their verdicts" \
    "rm -rf \"\$KISS_SIM_TMP/sdfix\" && mkdir -p \"\$KISS_SIM_TMP/sdfix\" \
     && bash sim/mk_sd_psbts.sh \"\$KISS_SIM_TMP/sdfix\" \
     && bash sim/check_sd_psbts.sh \"\$KISS_SIM_TMP/sdfix\""

run "independent signature export comparison" \
    "python3 tools/test_compare_psbt_signatures.py"

run "NVS forensic scanner" \
    "python3 tools/test_nvs_seed_scan.py | tee \"\$KISS_SIM_TMP/nvs.log\" \
     && grep -q 'PASS: recovery survives damaged NVS metadata' \"\$KISS_SIM_TMP/nvs.log\" \
     && bash tools/test_nvs_seed_check.sh | tee \"\$KISS_SIM_TMP/nvsc.log\" \
     && grep -q 'PASS: nvs_seed_check.sh plumbing' \"\$KISS_SIM_TMP/nvsc.log\""

run "parser fuzz (ASAN + UBSAN)" \
    "bash sim/build_fuzz.sh && \"\$KISS_SIM_TMP/kissfuzz\" | tee \"\$KISS_SIM_TMP/fuzz.log\" \
     && grep -q 'ALL FUZZ PASS' \"\$KISS_SIM_TMP/fuzz.log\""

run "text fit (build)" "bash sim/build_fitcheck.sh"
if [ "$PF_SWEEP" = 1 ]; then
    run "text fit (all 21)" "FITCHECK_SELFTEST=1 \"\$KISS_SIM_TMP/kissfit\""
else
    for L in $PF_LANG_LIST; do
        run "text fit ($L)" "FITCHECK_SELFTEST=1 SIM_LANG=$L \"\$KISS_SIM_TMP/kissfit\""
    done
fi
run "accent vs status colour" "bash sim/build_themecheck.sh && \"\$KISS_SIM_TMP/kisstheme\""
run "on-video overlay text (build)" "bash sim/build_osdcheck.sh"
if [ "$PF_SWEEP" = 1 ]; then
    run "on-video overlay text (all 21)" "\"\$KISS_SIM_TMP/kissosd\""
else
    for L in $PF_LANG_LIST; do
        run "on-video overlay text ($L)" "SIM_LANG=$L \"\$KISS_SIM_TMP/kissosd\""
    done
fi

# The walk last: it is the slowest, and every check above tells you something
# useful about a tree the walk would only derail on.
if [ "$PF_SWEEP" = 1 ]; then
    run "screen walk (all 21)" \
        "bash sim/build_sim.sh && bash sim/run_overlapcheck.sh"
else
    run "screen walk ($PF_LANG_LIST)" \
        "bash sim/build_sim.sh && OVERLAPCHECK_LANGS=\"$PF_LANG_LIST\" OVERLAPCHECK_STRICT=1 bash sim/run_overlapcheck.sh"
fi
run "screens no gate sees" "SCREENCOVER_STRICT=1 python3 tools/check_screen_coverage.py"
# AFTER the walk, and not with the other pure python above it: it compares the
# frames the walk saves, and preflight gives every run a fresh KISS_SIM_TMP, so
# ahead of the walk the scratch is empty and it exits 1 every time. CI puts it
# here for the same reason, in the comment on its own smoke walk step.
#
# ...and it RENDERS them first, which this did not. The overlap build writes no
# images by design and check_screen_coverage drives the sim in list mode, so
# nothing in this script had ever put a frame in the scratch: the gate read an
# empty directory and every run of it here proved nothing. CI does not have the
# hole because it has a "sim smoke walk" step whose whole job is this, and the
# comment on that step says so. Same shape as check_links.py, which this script
# listed and never ran -- a gate that cannot fail is not a gate.

# COLD BOOT, and BEFORE the walk below rather than after it: the binary sweeps
# the scratch's frames as it starts, so a cold run afterwards would take the
# frames the tap gate is about to read. A process per mode because a run can only
# be cold once -- sim/sim_main.c's cold_corner() says what each mode asks, what
# it cost to run them here and what is still left to the glass. Mode 2 is the
# reported bug; mode 1 passes with or without the fix, so the loop is the gate
# and no single mode is.
run "the corner shortcut from a cold boot" \
    "for m in 1 2 3 4 5 6; do SIM_LANG=en KISS_COLD_CORNER=\$m \
       \"\$KISS_SIM_TMP/fruitsim\" || exit 1; done"
# The shared send screens, in their own process for the same reason.
run "the shared send screens" \
    "SIM_LANG=en SIM_SHARED=1 \"\$KISS_SIM_TMP/fruitsim\" > \"\$KISS_SIM_TMP/sim_shared.log\""
run "a walk tap that hits nothing" \
    "SIM_LANG=en \"\$KISS_SIM_TMP/fruitsim\" > \"\$KISS_SIM_TMP/sim_en.log\" \
     && python3 tools/check_sim_taps.py --selftest \
     && python3 tools/check_sim_taps.py"
# Straight after that walk, because it reads the frames it left. A FAILURE, not
# a note: this used to count commits and print the number, nobody acted on it,
# and by 2026-12-12 the published guide showed RANDOMNESS AUDIT on a screen the
# signer calls ENTROPY AUDIT. GREEN is drawn by a walk of its own, in its own
# scratch, because it saves under the same frame names.
run "the docs pictures match the screens" \
    "python3 tools/gen_docs_shots.py --fresh \
     && python3 tools/gen_docs_shots.py --fresh testnet"
run "the green review pictures match the screens" \
    "mkdir -p \"\$KISS_SIM_TMP/green\" \
     && KISS_SIM_TMP=\"\$KISS_SIM_TMP/green\" SIM_LANG=en SIM_ACCENT=GREEN \
        \"\$KISS_SIM_TMP/fruitsim\" > \"\$KISS_SIM_TMP/sim_green.log\" \
     && KISS_SIM_TMP=\"\$KISS_SIM_TMP/green\" python3 tools/gen_docs_shots.py --fresh green"

# --- the other boards, collected ------------------------------------------
for pid in $LANE_PIDS; do wait "$pid"; done
for B in $PF_BOARDS; do
    [ "$B" = guition ] && continue
    [ -d "$LANES" ] || break
    cat "$LANES/$B.out" 2>/dev/null
    if [ ! -s "$LANES/$B.table" ]; then
        # A lane that died before its table is a failure, never a silence.
        echo "  $B: lane                                     FAILED"
        NAMES+=("$B: lane"); RESULTS+=("FAILED"); FAILED=$((FAILED + 1)); N=$((N + 1))
        continue
    fi
    while IFS=$'\t' read -r name result; do
        NAMES+=("$name"); RESULTS+=("$result"); N=$((N + 1))
        [ "$result" = FAILED ] && FAILED=$((FAILED + 1))
        [ "$result" = NOTE ] && NOTED=$((NOTED + 1))
    done < "$LANES/$B.table"
done

# --- the table ------------------------------------------------------------
echo
echo "  ------------------------------------------------------------"
for i in "${!NAMES[@]}"; do
    printf '  %-46s %s\n' "${NAMES[$i]}" "${RESULTS[$i]}"
done
echo "  ------------------------------------------------------------"
echo

if [ "$FAILED" -gt 0 ]; then
    if [ "$NOTED" -gt 0 ]; then
        echo "preflight: $FAILED of $N failed, $NOTED with a NOTE. Logs in $LOGS"
    else
        echo "preflight: $FAILED of $N failed. Logs in $LOGS"
    fi
    echo "Do not push. CI runs these plus the container build and the installer checks."
    exit 1
fi

if [ "$NOTED" -gt 0 ]; then
    echo "preflight: $N of $N passed, $NOTED with a NOTE -- read those logs."
else
    echo "preflight: $N of $N passed."
fi
echo "Still unread by anything here: the ESP-IDF container build, and CI itself."
echo "Read the run after the push -- desktop tests has been red for ten hours before now."
