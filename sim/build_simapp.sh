#!/bin/bash
# Build the INTERACTIVE simulator -> /tmp/kissapp   (needs SDL2: brew install sdl2)
#
# This is the third link line in the repo, and the first one that puts the two
# halves together. sim/build_sim.sh compiles the UI and fakes the crypto in
# sim/sim_main.c; sim/build_test.sh compiles the real crypto and no UI. Neither
# is something a person can open. This is both: every screen, over real
# libwally, driven by sim/simapp.c's window instead of a script.
#
# Nothing here may be a fake. The moment the fingerprint on the screen is not
# the fingerprint the device would show for the same words, the simulator stops
# being worth publishing -- a visitor could check it against their own signer
# and be told a lie.
set -e
cd "$(dirname "$0")/.."

. sim/sim_tmp.sh

LVGL=managed_components/lvgl__lvgl
WALLY=components/libwally-core
SRCS=$(find "$LVGL/src" -name '*.c' \
  ! -path '*/drivers/*' \
  ! -path '*/libs/freetype/*' ! -path '*/libs/ffmpeg/*' ! -path '*/libs/rlottie/*' \
  ! -path '*test*' ! -path '*demos*' ! -path '*examples*')
VER=$(head -1 VERSION)
clang ${KISS_WERROR:+-Werror} -O1 -Wall -Wextra -Wno-unused-parameter -Wno-implicit-const-int-float-conversion -Wno-missing-field-initializers -Wno-deprecated-declarations \
  $KISS_BOARD_CFLAGS -DSIMULATOR -DLV_CONF_INCLUDE_SIMPLE -DLV_LVGL_H_INCLUDE_SIMPLE \
  -DNDEBUG=1 -DBUILD_MINIMAL=1 -DECMULT_WINDOW_SIZE=8 \
  -DKISS_VERSION_STR="\"$VER\"" \
  -I"$LVGL" -DPQ_SHA256_COMPRESS_HOOK=1 -Isim -Imain -Icomponents/cUR/src -Icomponents/slhdsa -Icomponents/slhdsa/upstream \
  -I"$WALLY" -I"$WALLY/upstream" -I"$WALLY/upstream/include" \
  -I"$WALLY/upstream/src" -I"$WALLY/upstream/src/ccan" \
  -I"$WALLY/upstream/src/secp256k1" -I"$WALLY/upstream/src/secp256k1/src" \
  -I"$WALLY/upstream/src/secp256k1/include" \
  $(sdl2-config --cflags) \
  $SRCS \
  "$WALLY/upstream/src/amalgamation/combined.c" \
  main/main.c $KISS_SPRITES_SRC $KISS_ART_SRCS main/game_bg.c main/kiss_art.c main/kiss_art_rle.c main/kiss_ui.c main/kiss_touch.c main/kiss_theme.c main/kiss_terms.c main/kiss_info.c main/kiss_recv.c main/kiss_sign.c main/kiss_ecash_ui.c main/kiss_msg_ui.c main/kiss_scan.c main/kiss_settings.c main/kiss_fw.c main/kiss_pqsig.c components/slhdsa/pq_hw_sha.c components/slhdsa/upstream/slh_dsa.c components/slhdsa/upstream/slh_sha2.c components/slhdsa/upstream/sha2_256.c components/slhdsa/upstream/sha2_512.c main/kiss_fw_ui.c main/kiss_setup.c main/kiss_cardtask.c main/kiss_duress.c main/kiss_gword.c main/kiss_coverword.c main/kiss_duress_ui.c main/kiss_ykwatch.c main/kiss_yubikey_ui.c main/kiss_word_ui.c main/kiss_usage.c main/kiss_backup.c main/kiss_sp.c main/i18n.c main/i18n_tables.c $KISS_FONT_SRCS main/flag_imgs.c main/qr_transport.c main/platform_sd.c main/kiss_kef.c main/kiss_dice_q.c main/kiss_rngq.c main/kiss_rngaudit.c main/kiss_cards_q.c main/kiss_rehearse.c main/kiss_fpfind.c \
  main/kiss_crypto.c main/kiss_ecash.c main/kiss_msgsign.c main/kiss_psbt.c main/kiss_cardwallet.c main/kiss_seedkeeper.c main/kiss_satochip.c main/kiss_satocard.c main/kiss_payee.c main/kiss_seed.c main/kiss_seed_sd.c main/kiss_kef_crypto.c main/kiss_pbkdf2.c main/kiss_tapent.c main/kiss_dice.c main/kiss_lastword.c \
  components/cUR/src/*.c components/cUR/src/types/*.c components/cUR/src/sha256/sha256.c \
  sim/simapp.c \
  $(sdl2-config --libs) -lm -o "$KISS_SIM_TMP/kissapp"
echo "built $KISS_SIM_TMP/kissapp for $KISS_BOARD"
