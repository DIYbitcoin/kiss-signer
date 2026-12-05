#!/bin/sh
# Rebuild the browser simulator (docs/sim/kiss-sim.{js,wasm}) on a machine with
# no emscripten, in one command:
#
#     sh tools/build_wasm_docker.sh            # from HEAD
#     sh tools/build_wasm_docker.sh <commit>   # from any commit
#
# It builds from a clean copy of the commit, never the working tree: the tree
# often holds another task's unfinished firmware, and whatever is built here
# ships on the public site. The copy lives under $HOME because colima only
# shares the home folder with Docker, and it is removed on every exit.
#
# The image is the official emscripten one, the same tag every earlier rebuild
# used. It is about 3.3 GB, so this script never downloads it: if it is
# missing, it says how and stops.
set -eu
cd "$(dirname "$0")/.."

IMAGE="emscripten/emsdk:7.0.1"
COMMIT=$(git rev-parse --verify "${1:-HEAD}^{commit}")

if ! docker info >/dev/null 2>&1; then
    echo "Docker is not running. Start it (colima start) and run this again."
    exit 1
fi
if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    echo "The emscripten image is missing (about 3.3 GB). Get it with:"
    echo "    docker pull $IMAGE"
    exit 1
fi
if [ ! -d managed_components/lvgl__lvgl ]; then
    echo "managed_components/lvgl__lvgl is missing; build the firmware once so"
    echo "the component manager downloads it, then run this again."
    exit 1
fi

COPY=$(mktemp -d "$HOME/kiss-wasm.XXXXXX")
trap 'rm -rf "$COPY"' EXIT
trap 'exit 130' INT TERM

git archive "$COMMIT" | tar -x -C "$COPY"
mkdir -p "$COPY/managed_components"
cp -R managed_components/lvgl__lvgl "$COPY/managed_components/"

echo "building the browser simulator from $(git rev-parse --short "$COMMIT")"
docker run --rm -v "$COPY:/src" -w /src "$IMAGE" bash tools/build_wasm.sh \
    >"$COPY/build.log" 2>&1 || { tail -30 "$COPY/build.log"; exit 1; }

cp "$COPY/docs/sim/kiss-sim.js" "$COPY/docs/sim/kiss-sim.wasm" docs/sim/
python3 tools/check_sim_fresh.py
echo "docs/sim/kiss-sim.js and kiss-sim.wasm are rebuilt and not committed."
echo "Check the demos: open guide.html?selftest#tour from a local server; each says PASS or shows what changed."
