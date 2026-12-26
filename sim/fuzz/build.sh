#!/bin/bash
# Build the fuzz targets in this folder -> $KISS_SIM_TMP/fuzz_<target>
#
#   bash sim/fuzz/build.sh [target...]          needs a clang with libFuzzer (Linux)
#   bash sim/fuzz/build.sh replay [target...]   -> replay_<target>, runs saved inputs, any clang
#
# The address and undefined behaviour checks stop the run at the first bad
# read, write or number. Same vendored libwally and flags as the device.
set -e
cd "$(dirname "$0")/../.."

. sim/sim_tmp.sh

MODE=fuzz
[ "${1:-}" = replay ] && { MODE=replay; shift; }
[ $# -gt 0 ] || set -- psbt qr camera reader card backup files

CC="${KISS_FUZZ_CC:-clang}"
WALLY=components/libwally-core
SAN="-fsanitize=address,undefined"
[ $MODE = fuzz ] && SAN="$SAN,fuzzer"
OBJ="$KISS_SIM_TMP/fuzzobj-$MODE"
mkdir -p "$OBJ"

# Whoever makes a QR code can give it correct error correction, and a fuzzer
# cannot, so the camera target is built with that one step answering yes.
python3 - components/k_quirc/src/k_quirc_decode.c "$OBJ/k_quirc_decode.c" <<'PY'
import sys
s = open(sys.argv[1]).read()
line = "    err = correct_block(dst, ecc);\n"
if s.count(line) != 1:
    sys.exit("sim/fuzz: the error correction call in k_quirc_decode.c moved")
s = s.replace(line, line + "    err = K_QUIRC_SUCCESS;\n")
open(sys.argv[2], "w").write(s)
PY
QUIRC="$OBJ/k_quirc_decode.c"
for f in components/k_quirc/src/*.c; do
    [ "${f##*/}" = k_quirc_decode.c ] || QUIRC="$QUIRC $f"
done

# float-cast-overflow is off: k_quirc turns a far away corner into a whole
# number that way, and the ESP32-P4 and every desktop chip clamp or wrap it.
for t in "$@"; do
    python3 sim/kcc.py "$CC" -g -O1 -w $SAN -fno-sanitize-recover=undefined \
      -fno-sanitize=float-cast-overflow -fno-omit-frame-pointer \
      $([ $MODE = replay ] && echo -DKISS_FUZZ_REPLAY=1) \
      -DNDEBUG=1 -DBUILD_MINIMAL=1 -DECMULT_WINDOW_SIZE=8 -DAVOID_UNALIGNED_ACCESS=1 \
      -DPQ_SHA256_COMPRESS_HOOK=1 \
      '-DK_QUIRC_LOGW(...)=((void)0)' '-DK_QUIRC_LOGD(...)=((void)0)' \
      -DKISS_VERSION_STR="\"$(head -1 VERSION)\"" \
      -I"$WALLY" -I"$WALLY/upstream" -I"$WALLY/upstream/include" -I"$WALLY/upstream/src" \
      -I"$WALLY/upstream/src/ccan" -I"$WALLY/upstream/src/secp256k1" \
      -I"$WALLY/upstream/src/secp256k1/src" -I"$WALLY/upstream/src/secp256k1/include" \
      -Imain -Isim/fuzz -Isim/shims -Icomponents/cUR/src -Icomponents/k_quirc/src \
      -Icomponents/k_quirc/include -Icomponents/slhdsa -Icomponents/slhdsa/upstream \
      "$WALLY/upstream/src/amalgamation/combined.c" \
      components/cUR/src/*.c components/cUR/src/types/*.c components/cUR/src/sha256/sha256.c \
      $QUIRC \
      components/slhdsa/pq_hw_sha.c components/slhdsa/upstream/slh_dsa.c components/slhdsa/upstream/slh_sha2.c components/slhdsa/upstream/sha2_256.c components/slhdsa/upstream/sha2_512.c \
      main/kiss_crypto.c main/kiss_psbt.c main/kiss_sp.c main/kiss_ecash.c main/kiss_msgsign.c main/kiss_seed.c main/kiss_seed_sd.c main/kiss_kef.c main/kiss_kef_crypto.c main/kiss_pbkdf2.c main/kiss_satocard.c main/kiss_satochip.c main/kiss_seedkeeper.c main/kiss_cardwallet.c main/kiss_ccid.c main/kiss_fido.c main/platform_sd.c main/kiss_usage.c main/kiss_payee.c main/kiss_backup.c main/kiss_duress.c main/kiss_gword.c main/kiss_coverword.c main/qr_transport.c main/kiss_cards_q.c main/kiss_fw.c main/kiss_pqsig.c \
      sim/fuzz/$t.c $([ $MODE = replay ] && echo sim/fuzz/replay.c) \
      -lm -o "$KISS_SIM_TMP/${MODE}_$t"
    echo "built $KISS_SIM_TMP/${MODE}_$t"
done
