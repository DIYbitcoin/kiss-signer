#!/bin/sh
# The quick half of the desktop CI lane, on one commit, in about two seconds.
#
#   sh tools/quickcheck.sh            # HEAD
#   sh tools/quickcheck.sh <commit>   # what the push hook passes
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
# uncommitted work in progress can neither fail nor rescue a push.
#
# The list is the desktop-tests.yml steps from "i18n generator drift" to
# "preflight still covers this lane". A step added there that needs no build
# belongs here too.
set -u
REV="${1:-HEAD}"
SHA=$(git rev-parse --verify "$REV^{commit}") || exit 2
TOP=$(git rev-parse --show-toplevel)
T=$(mktemp -d "${TMPDIR:-/tmp}/kiss-quickcheck.XXXXXX")
cleanup() { rm -rf "$T"; git -C "$TOP" worktree prune; }
trap cleanup EXIT
git -C "$TOP" worktree add -q --detach "$T/tree" "$SHA" || exit 2
cd "$T/tree" || exit 2
unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE

FAILED=""
step() {
    name="$1"; shift
    if ! sh -c "$*" >"$T/log" 2>&1; then
        FAILED="$FAILED
  $name"
        echo "FAILED: $name"
        grep -E "ERROR|FAIL|error|differ|^[-+][^-+]" "$T/log" | head -8 | sed 's/^/    /'
    fi
}

step "i18n generator drift" \
    "python3 tools/gen_i18n.py && git diff --exit-code -- main/i18n_keys.h main/i18n_tables.c 'tools/fonts/glyphs_*.txt'"
step "no new unreferenced i18n keys" "python3 tools/check_i18n_orphans.py"
step "decisions index" "python3 tools/gen_decisions.py --check"
step "glossary words" "python3 tools/check_vocab.py"
step "docs links" \
    "python3 tools/check_links.py --selftest && python3 tools/check_links.py && python3 tools/gen_boards.py --check"
step "refusal words in every language" "python3 tools/check_stop_reasons.py"
step "every checker is run" "GATECHECK_SELFTEST=1 python3 tools/check_gates.py"
step "board switch" "python3 tools/check_board_switch.py --selftest"
step "burn recipe readers" \
    "python3 tools/check_sig_scheme.py --selftest && python3 tools/check_efuse_fresh.py --selftest && python3 tools/check_release_lane.py --selftest && python3 tools/check_art_provenance.py --selftest && python3 tools/check_art_provenance.py"
step "preflight covers the lane" "CHECKPREFLIGHT_SELFTEST=1 python3 tools/check_preflight.py"

if [ -n "$FAILED" ]; then
    echo
    echo "quickcheck: $(git rev-parse --short "$SHA") would fail desktop CI on:$FAILED"
    echo "Fix it in a new commit, then push again."
    exit 1
fi
echo "quickcheck: $(git rev-parse --short "$SHA") passes the quick CI steps"
