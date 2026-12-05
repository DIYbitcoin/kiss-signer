#!/bin/bash
# Build the overlay text gate (see sim/osdcheck.c).
#
# Links the composer, the strip cache, the theme and the fonts, the way
# sim/build_fitcheck.sh does. main/scan_osd.c used to be excluded here on
# purpose; it no longer exists.
set -e
cd "$(dirname "$0")/.."

. sim/sim_tmp.sh

LVGL=managed_components/lvgl__lvgl
SRCS=$(find "$LVGL/src" -name '*.c' \
  ! -path '*/drivers/*' \
  ! -path '*/libs/freetype/*' ! -path '*/libs/ffmpeg/*' ! -path '*/libs/rlottie/*' \
  ! -path '*test*' ! -path '*demos*' ! -path '*examples*')
python3 sim/kcc.py clang ${KISS_WERROR:+-Werror} -O1 -Wall -Wextra -Wno-unused-parameter -Wno-implicit-const-int-float-conversion -Wno-missing-field-initializers -Wno-deprecated-declarations $KISS_BOARD_CFLAGS -DSIMULATOR -DLV_CONF_INCLUDE_SIMPLE -DLV_LVGL_H_INCLUDE_SIMPLE \
  -I"$LVGL" -Isim -Imain \
  $SRCS main/osd_text.c main/osd_strips.c main/kiss_theme.c main/kiss_terms.c main/i18n.c main/i18n_tables.c $KISS_FONT_SRCS \
  sim/osdcheck.c \
  -lm -o "$KISS_SIM_TMP/kissosd"
echo "built $KISS_SIM_TMP/kissosd for $KISS_BOARD"
