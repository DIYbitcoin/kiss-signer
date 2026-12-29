#!/bin/sh
# The quick half of the desktop CI lane, on one commit, in about two seconds.
#
#   sh tools/quickcheck.sh                     # HEAD
#   sh tools/quickcheck.sh <commit>            # what the push hook passes
#   sh tools/quickcheck.sh --base <old> <new>  # fail only on what <new> breaks
#
# WHY. Desktop tests sat red on develop across eight pushes from 2026-11-26
# to 2026-11-29. Every one of them died in a step listed here (the glossary,
# the decisions index, the board switch), each a pure Python read of the tree
# that takes well under a second, and none of them was run before the push.
# The old push hook was removed on 2026-08-31 because it ran the whole suite
# for three minutes behind a silent GitHub Desktop button; this runs only the
# steps that need no compiler, so the button barely notices.
#
# It reads the COMMIT, not the working tree: a temporary checkout of it, so
# uncommitted work in progress can neither fail nor rescue it.
#
# --base is what the commit hook uses. A commit is refused only for a step
# that passes on <old> and fails on <new>, so a commit that fixes one broken
# step is never held up by another one that was already broken before it.
#
# A commit's result never changes, so each one is kept under
# <git common dir>/quickcheck-2/<sha> and a second ask is free. Raise the
# number when a step is split or renamed, so no old result is compared.
#
# The list is the desktop-tests.yml steps from "i18n generator drift" to
# "preflight still covers this lane". A step added there that needs no build
# belongs here too.
set -u
# Inside a commit hook git points GIT_INDEX_FILE at the index being
# committed; a worktree made with it set would write its own index there.
# The caller has already turned that index into a commit, so drop it.
unset GIT_INDEX_FILE GIT_WORK_TREE
BASE=""
if [ "${1:-}" = "--base" ]; then BASE="${2:?--base needs a commit}"; shift 2; fi
REV="${1:-HEAD}"
TOP=$(git rev-parse --show-toplevel)
CACHE="$(cd "$TOP" && git rev-parse --path-format=absolute --git-common-dir)/quickcheck-2"
mkdir -p "$CACHE"

# run_on <sha>: leave the failed step names in $CACHE/<sha>.fails (empty when
# clean) and each failed step's own output in $CACHE/<sha>.<n>.log.
run_on() {
    sha="$1"
    [ -f "$CACHE/$sha.fails" ] && return 0
    T=$(mktemp -d "${TMPDIR:-/tmp}/kiss-quickcheck.XXXXXX")
    git -C "$TOP" worktree add -q --detach "$T/tree" "$sha" || { rm -rf "$T"; return 2; }
    (
        cd "$T/tree" || exit 2
        unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE
        : > "$T/fails"
        n=0
        step() {
            name="$1"; shift
            n=$((n + 1))
            if ! sh -c "$*" >"$T/log" 2>&1; then
                echo "$name" >> "$T/fails"
                grep -E "ERROR|FAIL|error|differ|^[-+][^-+]" "$T/log" | head -8 \
                    > "$CACHE/$sha.$n.log"
                printf '%s\n' "$name" > "$CACHE/$sha.$n.name"
            fi
        }
        step "i18n generator drift" \
            "python3 tools/gen_i18n.py && git diff --exit-code -- main/i18n_keys.h main/i18n_tables.c 'tools/fonts/glyphs_*.txt'"
        step "no new unreferenced i18n keys" "python3 tools/check_i18n_orphans.py"
        step "decisions index" "python3 tools/gen_decisions.py --check"
        step "glossary words" "python3 tools/check_vocab.py"
        step "docs name what the screen shows" \
            "python3 tools/check_doc_labels.py --selftest && python3 tools/check_doc_labels.py"
        # Apart, because --base compares steps by name: main has no board list
        # script yet, and in one step that hid a dead link added there.
        step "docs links" \
            "python3 tools/check_links.py --selftest && python3 tools/check_links.py"
        step "board list" "python3 tools/gen_boards.py --check"
        step "refusal words in every language" "python3 tools/check_stop_reasons.py"
        step "every checker is run" "GATECHECK_SELFTEST=1 python3 tools/check_gates.py"
        step "board switch" "python3 tools/check_board_switch.py --selftest"
        step "burn recipe readers" \
            "python3 tools/check_sig_scheme.py --selftest && python3 tools/check_efuse_fresh.py --selftest && python3 tools/check_release_lane.py --selftest && python3 tools/check_art_provenance.py --selftest && python3 tools/check_art_provenance.py"
        step "preflight covers the lane" "CHECKPREFLIGHT_SELFTEST=1 python3 tools/check_preflight.py"
        mv "$T/fails" "$CACHE/$sha.fails"
    )
    rc=$?
    rm -rf "$T"
    git -C "$TOP" worktree prune
    return $rc
}

SHA=$(git rev-parse --verify "$REV^{commit}") || exit 2
run_on "$SHA" || exit 2
if [ -n "$BASE" ]; then
    BSHA=$(git rev-parse --verify "$BASE^{commit}") || exit 2
    run_on "$BSHA" || exit 2
    NEW=$(grep -vxF -f "$CACHE/$BSHA.fails" "$CACHE/$SHA.fails")
    [ $? -le 1 ] || exit 2       # 1 is nothing new, more is a grep that failed
else
    NEW=$(cat "$CACHE/$SHA.fails") || exit 2
fi
SHORT=$(git rev-parse --short "$SHA")
if [ -z "$NEW" ]; then
    if [ -n "$BASE" ] && [ -s "$CACHE/$SHA.fails" ]; then
        echo "quickcheck: $SHORT breaks nothing new (still failing from before:"
        sed 's/^/  /' "$CACHE/$SHA.fails"
        echo ")"
    else
        echo "quickcheck: $SHORT passes the quick CI steps"
    fi
    exit 0
fi
printf '%s\n' "$NEW" | while IFS= read -r name; do
    echo "FAILED: $name"
    for f in "$CACHE/$SHA".*.name; do
        [ "$(cat "$f")" = "$name" ] && sed 's/^/    /' "${f%.name}.log"
    done
done
echo
if [ -n "$BASE" ]; then
    echo "quickcheck: this change breaks desktop CI on:"
else
    echo "quickcheck: $SHORT would fail desktop CI on:"
fi
printf '%s\n' "$NEW" | sed 's/^/  /'
exit 1
