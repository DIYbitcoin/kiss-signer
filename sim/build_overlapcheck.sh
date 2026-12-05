#!/bin/bash
# Build the text overlap gate (see sim/overlapcheck.c).
#
# Same link line as sim/build_sim.sh, because the gate walks real wallet
# screens and needs the whole UI to build them. It reuses sim/sim_main.c's
# scripted walk too: -DOVERLAPCHECK turns every save() in that walk into a
# checkpoint and suppresses the .ppm writes, so the gate and the screenshots
# can never disagree about which screens exist.
set -e
cd "$(dirname "$0")/.."

. sim/sim_tmp.sh

LVGL=managed_components/lvgl__lvgl
SRCS=$(find "$LVGL/src" -name '*.c' \
  ! -path '*/drivers/*' \
  ! -path '*/libs/freetype/*' ! -path '*/libs/ffmpeg/*' ! -path '*/libs/rlottie/*' \
  ! -path '*test*' ! -path '*demos*' ! -path '*examples*')
VER=$(head -1 VERSION)
python3 sim/kcc.py clang ${KISS_WERROR:+-Werror} -O1 -Wall -Wextra -Wno-unused-parameter -Wno-implicit-const-int-float-conversion -Wno-missing-field-initializers -Wno-deprecated-declarations $KISS_BOARD_CFLAGS -DSIMULATOR -DKISS_NO_WALLY -DKISS_SIM_WALK -DOVERLAPCHECK -DLV_CONF_INCLUDE_SIMPLE -DLV_LVGL_H_INCLUDE_SIMPLE -DKISS_VERSION_STR="\"$VER\"" \
  -I"$LVGL" -DPQ_SHA256_COMPRESS_HOOK=1 -Isim -Imain -Icomponents/cUR/src -Icomponents/slhdsa -Icomponents/slhdsa/upstream \
  $SRCS main/main.c $KISS_SPRITES_SRC $KISS_ART_SRCS main/game_bg.c main/kiss_art.c main/kiss_art_rle.c main/kiss_ui.c main/kiss_touch.c main/kiss_theme.c main/kiss_terms.c main/kiss_info.c main/kiss_recv.c main/kiss_sign.c main/kiss_ecash_ui.c main/kiss_msgsign.c main/kiss_msg_ui.c main/kiss_scan.c main/kiss_settings.c main/kiss_fw.c main/kiss_pqsig.c components/slhdsa/pq_hw_sha.c components/slhdsa/upstream/slh_dsa.c components/slhdsa/upstream/slh_sha2.c components/slhdsa/upstream/sha2_256.c components/slhdsa/upstream/sha2_512.c main/kiss_fw_ui.c main/kiss_setup.c main/kiss_cardtask.c main/kiss_duress.c main/kiss_gword.c main/kiss_coverword.c main/kiss_duress_ui.c main/kiss_ykwatch.c main/kiss_yubikey_ui.c main/kiss_word_ui.c main/kiss_usage.c main/kiss_backup.c main/kiss_sp.c main/i18n.c main/i18n_tables.c $KISS_FONT_SRCS main/flag_imgs.c main/qr_transport.c main/platform_sd.c main/kiss_kef.c main/kiss_dice_q.c main/kiss_rngq.c main/kiss_rngaudit.c main/kiss_cards_q.c main/kiss_rehearse.c main/kiss_fpfind.c \
  components/cUR/src/*.c components/cUR/src/types/*.c components/cUR/src/sha256/sha256.c \
  sim/sim_main.c sim/overlapcheck.c \
  -lm -o "$KISS_SIM_TMP/kissoverlap"
echo "built $KISS_SIM_TMP/kissoverlap for $KISS_BOARD"
