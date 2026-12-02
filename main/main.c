#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

#ifndef SIMULATOR  // ESP-only: the logs and the FreeRTOS loop in app_main; the
                   // board itself lives behind kiss_board.h
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif
#include "lvgl.h"
#include "kiss_board.h"
#include "sprites.h"
#include "kiss_art.h"
#include "menu_img.h"
#include "menu_logo.h"
#include "gameover_img.h"
#include "game_bg.h"
#include "kiss_img.h"
#include "kiss_fonts.h"   // font_kiss_mono23: the 3.5in fingerprint chip
#include "tile_lbls.h"   // TILE_LBL_Y (strips replaced by live i18n labels)
#include "i18n.h"
#include "kiss_ui.h"
#include "kiss_usage.h"   // has a coordinator ever spoken: the home's next step
#include "kiss_recv.h"
#include "kiss_sign.h"
#include "kiss_ecash_ui.h"
#include "kiss_scan.h"
#include "kiss_settings.h"
#include "kiss_fw_ui.h"
#include "main.h"   // what this file exports; see the note there
#include "kiss_fw.h"   // kiss_fw_mark_valid: release the previous slot
#include "kiss_info.h"
#include "kiss_setup.h"
#include "kiss_seed.h"
#include "kiss_crypto.h"
#include "kiss_cardtask.h"   // a Satochip card session: its worker
#include "kiss_cryptobench.h"
#include "kiss_theme.h"
#include "kiss_panel.h"
#include "kiss_duress.h"
#include "kiss_gword.h"
#include "kiss_coverword.h"
#include "kiss_duress_ui.h"
#include "kiss_ykwatch.h"
#include "kiss_yubikey_ui.h"
#include "kiss_word_ui.h"
#include "kiss_rngaudit.h"
// platform_sd.c is compiled in BOTH builds (host dir vs SDMMC), and the home
// SD-storage badge probes it outside any device-only block, so its header is
// platform-agnostic here. kiss_crypto/camera_spike stay device-only: they
// pull in ESP headers the sim cannot compile.
#include "platform_sd.h"
#ifndef SIMULATOR
#include "kiss_crypto.h"
#include "camera_spike.h"
#endif


#ifndef SIMULATOR
static const char *TAG = "kiss";
#endif
#define SPRITE_SRC 132  // source sprite size


// ---------------- game ----------------
#define MAX_ENT 28
#define TRAIL_LEN 6       // trail length (per-frame redraw is bounded by the local-origin fix below)
#ifndef BLADE_MAX_SPAN
#define BLADE_MAX_SPAN SX(150)  // px: hard cap on blade length so a fast swipe / dropped frame can't
                            // stretch the redraw box across the screen (breaks the lag feedback loop)
#endif
#define TAP_BOX 22  // px, the same on every board: see the collector
#define GRAVITY 0.5f
#define TICK_MS 16
// Physics steps per game_tick. game_tick is an lv_timer, and a timer that
// comes due during a repaint runs once, after it, with no catch-up: LVGL sets
// last_run to the time it ran. So on a board whose repaint outlasts the gap
// between two ticks, every step the renderer eats is a step the fruit never
// take, and the game plays in slow motion instead of at a lower frame rate.
// The 4.3in already runs 43 to 51 ticks a second under a cutting finger (the
// table at MAX_LIVE_FRUIT). The 7in blends about 1.6 times the pixels through
// the same scalar code, and it plays slow on the glass; it has not been timed.
// There game_tick takes every step the wall clock owes, up to GAME_MAX_STEPS.
// A longer stall takes that many and drops the rest, so a hitch never lands
// as one long jump.
//
// A step there is GAME_STEP_MS of wall clock, not TICK_MS. The 4.3in the
// owner calls right has never run the design's 62.5 steps a second: it
// measured 58 with nobody cutting and 43 to 51 under a finger. 18 ms is 55
// a second, the middle of that, so the 7in plays at the pace the 4.3in is
// played at rather than one nobody has held. The 5in blends 2.4 times the
// 4.3in's pixels and turns every band a quarter besides, so it takes the same
// catch-up with the same numbers until its glass has been timed.
#if defined(KISS_BOARD_JC1060) || defined(KISS_BOARD_WS5)
#define KISS_GAME_CATCHUP 1
#define GAME_MAX_STEPS 3
#define GAME_STEP_MS 18
#elif defined(KISS_BOARD_GUITION) || defined(KISS_BOARD_WS35) || defined(KISS_BOARD_WS43)
#define KISS_GAME_CATCHUP 0
#else
#error "main.c: no physics catch-up choice for this board"
#endif

typedef struct {
  const lv_image_dsc_t *whole, *hl, *hr;
  int size, hsize;
  bool bomb, burst;
  uint32_t juice;
  int points;
  int8_t lift;     // added to launch speed. Negative = heavy, low arc.
  int8_t spin;     // max |deg/frame|
} def_t;

// A watermelon is a heavy slow three points and a cherry is a fast tumbling
// one. Sizes are untouched: make_sprite takes the pre-sized fast path on
// purpose, so real size variety means re-baking art (the 3.5in's sprites
// are baked at SX() of these numbers, so the numbers are SX() too). Character
// comes out of
// launch speed, spin rate and point value instead, which is free. The bomb
// gets a NEGATIVE lift deliberately -- a slower arc is a readable arc, which
// is the fix for bombs at high spawn rates being noise rather than threat.
static const def_t DEFS[] = {
    {&img_watermelon, &img_watermelon_half, &img_watermelon_halfr, SX(104), SX(104), false, false, 0xF0364C, 3, -3, 3},
    {&img_apple,      &img_apple_half,      &img_apple_halfr,       SX(94), SX(94), false, false, 0xF3E8C6, 1,  0, 5},
    {&img_orange,     &img_orange_half,     &img_orange_halfr,      SX(94), SX(94), false, false, 0xFF9E1B, 1,  0, 5},
    {&img_pineapple,  &img_pineapple_half,  &img_pineapple_halfr,  SX(112), SX(112), false, false, 0xFFD23A, 2, -2, 4},
    {&img_strawberry, NULL, NULL, SX(100), 0, false, true,  0xFF466E, 1,  1, 7},
    {&img_cherries,   NULL, NULL,  SX(90), 0, false, true,  0xE01F2A, 1,  2, 8},
    {&img_grapes,     NULL, NULL,  SX(94), 0, false, true,  0x9C4DCC, 1,  1, 6},
    {&img_bomb,       NULL, NULL,  SX(92), 0, true,  false, 0,        0, -2, 2},
};
#define NUM_DEFS (sizeof(DEFS) / sizeof(DEFS[0]))
#define BOMB_IDX (NUM_DEFS - 1)

typedef enum { K_NONE, K_FRUIT, K_HALF, K_JUICE } kind_t;
typedef struct {
  bool active;
  kind_t kind;
  bool bomb;
  bool gold;           // the rare frenzy fruit
  int defi;
  float x, y, vx, vy;
  float rot, av;       // degrees, and degrees per frame
  int size;
  int16_t rot_q;       // last angle actually pushed to LVGL
  lv_obj_t *obj;
} ent_t;

static ent_t s_ent[MAX_ENT];
static lv_obj_t *s_blade, *s_blade_glow;
static lv_point_precise_t s_trail[TRAIL_LEN];
static int s_trail_count;
static lv_obj_t *s_score_lbl;
static lv_obj_t *s_hearts[3];
static lv_obj_t *s_menu_panel;
static lv_obj_t *s_logo_lt[LOGO_LT_N];  // logo letters (children of the menu panel; drop in on entry)
static lv_obj_t *s_menu_fruit[MENU_FRUIT_N];  // accent fruit: hop in after the letters, then float
static bool s_menu_idle_drift;     // ...forever, unless menu_idle_drift_stop ends it
static lv_obj_t *s_over_panel, *s_over_lbl, *s_best_lbl, *s_newbest;
static int s_score, s_best, s_lives = 3;
// Combo is a TIME window, not a touch. Resetting only on finger-lift meant
// a fast player holding one long stroke accumulated a combo across four
// seconds of unrelated fruit, and a player who lifted between two fruit
// they clearly cut together got nothing.
#define COMBO_MS 350
static int s_combo_n;
static uint32_t s_combo_t;
static float s_combo_x, s_combo_y;
static const int COMBO_BONUS[] = {0, 0, 1, 3, 6, 10, 15, 21};
#define COMBO_MAX ((int)(sizeof COMBO_BONUS / sizeof COMBO_BONUS[0]) - 1)

// The rare gold fruit buys a few seconds of dense, bomb-free fruit. Largest
// raise to the game's ceiling for the least code, and it needs no new art.
#define FRENZY_MS 3200
static uint32_t s_frenzy_ms;
// Waves of deliberate quiet still owed after a big throw. Declared up here
// rather than beside the spawner that uses it, because start_game clears it
// and start_game is a thousand lines above.
static int s_wave_rest;
static int s_life_milestone; // highest 50-pt mark a bonus life was granted for
enum { ST_MENU, ST_PLAY, ST_OVER };
static int s_state = ST_MENU;
static bool s_prev_press;
// Home tiles arm on press but OPEN on release: opening under a
// still-pressed finger lets the release "click through" onto whatever LVGL
// button the new screen put beneath it (the sim caught this on the Sign
// chooser — the finger sat exactly on a chooser pill).
static int s_tile_pend;   // 0 none, 1 Sign, 2 Receive, 3 Keys/export
static bool s_fp_pend;    // fingerprint chip pressed; opens the card on release (so
                          // the live LVGL indev binds this press to home, not the
                          // full-screen overlay we are about to create)

static lv_timer_t *s_spawn_timer;  // handle so start_game can reset the difficulty ramp

// ---- hidden KISS Signer: revealed by drawing a "K" on the game menu (cover -> signer) ----
static lv_obj_t *s_home;         // baked KISS Signer menu (visual shell only, for now)
#define N_MOTES 5
static lv_obj_t *s_mote[N_MOTES];  // ambient idle life: dim dots drifting up
static lv_obj_t *s_tile_ttl[4];            // live tile labels (settle in on unlock)
// DECIDED: the home carries NO next-step line. It said "check your paper
// against these keys" until the paper was checked, then "pair a coordinator,
// then verify an address" until one had spoken, and it came off the bench as a
// first-time-user walkthrough on the screen the owner looks at every day. The
// order it was teaching is in docs/walkthrough.md, which is where the owner
// asked for it to live -- the same argument that took the passphrase line off
// this screen, a few paragraphs down in kiss_home_build().
//
// The tiles are the home. A signer that keeps suggesting the next thing is a
// signer that never finishes setting itself up.
// tile title string ids, in tile order (sign, receive, keys, settings).
// STR_H_TILE_WALLET is a legacy KEY NAME whose value has been "Keys" for a
// while; renaming the key would touch all 21 locale files for nothing.
static const int TILE_TTL_STR[4] = {STR_H_TILE_SIGN, STR_H_TILE_RECV,
                                    STR_H_TILE_WALLET, STR_H_TILE_SETTINGS};
static bool s_home_on;
// dev-seed fingerprint for the top-right chip; filled from the boot selftest on
// device (sim build has no libwally, keeps the placeholder)
static char s_fp_hex[12] = "--------";
static lv_obj_t *s_fp_chip;              // home fingerprint chip (updated at unlock)
static lv_obj_t *s_card_frame[4];        // live accent chrome over the baked skeleton:
static lv_obj_t *s_corner[4];            // the theme recolors these instantly, no re-bake
static lv_obj_t *s_underline, *s_chip_frame;
static lv_obj_t *s_theme_dot, *s_theme_lbl, *s_theme_cap;
// The theme tag is a control: the loop mark after its name, the press that is
// waiting for its release, and the corner of the screen that counts as a press
// on it (set by kiss_home_restyle when it places the tag; off the canvas until
// then, so nothing is a press on a tag that has not been placed).
static lv_obj_t *s_theme_loop;
static bool s_theme_pend;
static int s_theme_hx0 = 32767, s_theme_hy0 = 32767;
// The test-network mark: a breathing amber dot beside a themed word,
// the same shape the theme readout in the opposite corner already wears.
static lv_obj_t *s_net_dot;
static lv_obj_t *s_fp_cap;               // "fingerprint" caption under the chip frame
static lv_obj_t *s_fp_card;              // tap the chip -> what-this-number-means card
static lv_obj_t *s_fp_fly;               // transient: the code flying from the reveal card
static lv_obj_t *s_cam_lbl;              // bottom-center status/error slot
static lv_obj_t *s_sd_badge;             // home: SD-storage indicator (SD mode only)
static bool s_sd_badge_live;             // SD mode + card in: game_tick breathes it
#if KISS_PMIC
static lv_obj_t *s_batt_badge;           // home: the battery, only when one is fitted
static int s_batt_x0;                    // where it stands when the SD badge is hidden
static bool s_batt_low;                  // painted amber, so a restyle leaves it alone
#endif
static lv_obj_t *s_net_lbl;              // top-center test-network badge (hidden on mainnet)
static lv_obj_t *s_home_build_id;
static uint32_t s_home_act_t;          // idle auto-lock: last touch while unlocked
static lv_obj_t *s_lock_warn;            // "locking soon" toast, up for the last 30s
static uint32_t s_secret_act_t;          // secret-idle deadline: last touch on a
static uint32_t s_secret_rows;           // deadline row, and WHICH rows those were
// Sized by INK, not by time (the sampler below decimates to 10px moves). KISS
// itself is ~100 points; a circle drawn right around it is ~125 more. At 256
// that pair overflowed, and an overflow drops the TRAILING points -- which is
// exactly the modifier stroke the unlock now depends on, so it failed silently
// for the people who draw big.
// Was a 384 written here while enrolment wrote 512 of its own. Same number,
// one place: kiss_gword.h owns it now, beside the threshold that was already
// shared for exactly this reason.
#define GEST_MAX GW_MAX_PTS        // accumulated points across the strokes of the unlock draw
static lv_point_t s_gpt[GEST_MAX];
static uint8_t s_gid[GEST_MAX];     // stroke id per point (for same-stroke gap filling)
static int s_mx[GEST_MAX], s_my[GEST_MAX];  // scratch: the final stroke, for kiss_duress
static uint8_t s_msid[GEST_MAX];    // ...and its stroke ids, for kiss_gword
static int s_gn;
static int s_strokes;              // number of strokes in the current draw (KISS is many)
static int s_stroke_n0;            // index where the current stroke began (tap vs draw test)
static uint32_t s_gest_idle;       // ms since the last gesture activity (abandon timeout)
static bool s_gest_swallow;        // ignore the touch that just woke the screensaver
// The decoy opens with NO login screen in between, and detect_cover_word fires as
// soon as the word is recognizable -- which can be before the finger has
// finished the last S. Without this the remaining ink lands on the freshly
// revealed home and taps whatever tile is under it. The passphrase path never
// had the problem because its keyboard owns the touch.
static bool s_home_swallow;      // ignore the rest of the gesture that opened the signer
// KISS matched, but a stroke is configured, so the word alone is not yet an
// answer: hold briefly in case a modifier is on its way. Without this the word
// fires on the LIFT OF THE LAST S and the decoy opens before the owner can draw
// anything after it -- which made the configured stroke literally unreachable.
//
// BOTH doors wait this long, and that is the point. When only the decoy waited,
// the delay was a tell: the real signer appeared the instant the modifier
// stroke ended, the decoy appeared a beat later, so anyone who had once watched
// the owner unlock properly could read which door was taken without seeing the
// hand that drew it. On the one screen whose entire job is to be unreadable
// under duress, that is the wrong thing to leak. Equal waits leak nothing.
//
// 500, not 900. The window only has to cover finger-lift to finger-DOWN, since
// a touch restarts the count and the stroke is then classified normally. It
// never had to cover drawing the modifier itself, which is what made 900 too
// generous. Do not cut it much further: too short and the configured stroke
// starts being missed, which is the bug this whole mechanism exists to fix.
// How long the bare word gets to collect a modifier stroke, and therefore the
// whole cost of a successful unlock: everything else that used to be in the
// way is now either hidden behind it or gone. It cannot be zero -- a window of
// nothing is a passphrase door nobody can reach -- and it is not a security
// margin either, so 150ms is the shortest that still catches a mark drawn on
// purpose. Raise it if the mark starts being missed; nothing else depends on
// the number.
#define COVER_OPEN_DELAY_MS 150
static bool s_cover_pending;

// The owner's stroke landed. Points are already cleared, so this is not
// awaiting anything: it is holding the real signer back to the same beat the
// decoy opens on. Absolute deadline rather than the idle counter, because a
// stray touch must not be able to postpone a door the owner already opened.
static bool s_real_pending;
static uint32_t s_real_at;
static uint32_t s_cover_at;        // ...and the spare's, on the same clock
// Deriving the spare's keys INSIDE the 500ms window instead of after it.
//
// The window is not dead time that can be deleted: it is how long a modifier
// stroke has to begin, and it is what makes both doors open on the same beat.
// It was, though, 500ms of nothing followed by 485ms of PBKDF2, so the panel
// sat dead for a second and a half after the stroke ended.
//
// The derivation cannot just move to the front of the window on this task.
// game_tick is what polls the touch controller, so 485ms of blocking here is
// 485ms of a modifier stroke going unsampled -- a mark started 100ms after the
// lift would arrive as its own last fragment, classify as something else, and
// silently open the wrong door. It runs on CPU1 instead, and LVGL keeps CPU0.
//
// One writer: the task owns the prepared session and only while s_prep is
// PREP_RUN. The UI reads s_prep, and touches key material only at PREP_DONE,
// by which point the task has already exited.
enum { PREP_IDLE, PREP_RUN, PREP_DONE };
static volatile int s_prep;
static volatile int s_prep_rc;
static bool s_prep_drop;           // asked for while it ran; done when it lands
static bool s_open_pending;        // home is up, its keys are still landing
#ifdef SIMULATOR
#define SIM_PREP_TICKS 26          // ~440ms at TICK_MS: what the device takes
static int s_sim_prep_ticks;
#endif
static uint32_t s_home_swallow_t;  // last tick that gesture was still touching

// ---- idle attract-mode screensaver ----
#define IDLE_MS 300000             // show the screensaver after 5min with no touch (menu/game-over).
                                   // Cosmetic only, and it runs on the LOCKED cover, so it never
                                   // races the security timeout. That one is autolock_ms(): the
                                   // same 5 min on mainnet, an hour on a test network. Never assume
                                   // either is the longer of the pair.
#define SAVER_N 6
static lv_obj_t *s_saver;          // full-screen backdrop (img_saver)
static lv_obj_t *s_saver_fruit[SAVER_N];
static lv_obj_t *s_saver_hint;     // pulsing "tap to play" prompt
static bool s_saver_on;
static uint32_t s_idle_ms;
static void saver_hide(void);      // defined below; start_game (above it) needs it

// portable xorshift RNG (was esp_random) so the game compiles for device + simulator
//
// Was a fixed literal, which made every boot the same game down to the
// bomb timing. Seeded from the first touch instead: the tick it lands on
// and where it lands. Cosmetic entropy for a cosmetic generator -- nothing
// reached from here is security relevant (the game, the screensaver, and
// the fingerprint chip's scramble flourish at :1348), and the backup quiz
// uses its own generator elsewhere. Do not promote this to anything.
static uint32_t s_rng = 0x9e3779b9u;
static bool s_rng_seeded;
static void rng_seed(int x, int y) {
  if (s_rng_seeded) return;
  s_rng_seeded = true;
  uint32_t s = (uint32_t)lv_tick_get() * 2654435761u;
  s ^= ((uint32_t)x << 16) ^ (uint32_t)y;
  s ^= s << 13; s ^= s >> 17;
  if (s == 0) s = 0x9e3779b9u;   // xorshift is dead at zero
  s_rng = s;
}
static uint32_t rnd(uint32_t n) {
  s_rng ^= s_rng << 13;
  s_rng ^= s_rng >> 17;
  s_rng ^= s_rng << 5;
  return n ? s_rng % n : 0;
}
static int rnd_range(int a, int b) { return a + (int)rnd(b - a + 1); }

#ifdef SIMULATOR
// No panel to starve and no flash to write, so the desktop keeps the symbol
// and does nothing with it. kiss_fw_ui.c then has ONE shape on both sides,
// and the screen walk still reaches the WRITING stop with the same code path
// the device runs.
void kiss_backlight_set(int on) { (void)on; }
void kiss_backlight_level(int pct) { (void)pct; }
void kiss_panel_black(void) { }
#if KISS_PMIC
// No power chip on the desktop. No cell unless the walk hands one over, which
// is the board as it ships.
static kiss_batt_t s_sim_batt;
void kiss_board_batt_sim(const kiss_batt_t *b) {
  if (b) s_sim_batt = *b;
  else   memset(&s_sim_batt, 0, sizeof s_sim_batt);
}
bool kiss_board_batt_read(kiss_batt_t *b) {
  if (!b) return false;
  *b = s_sim_batt;
  return true;
}
#endif

// UPSIDE DOWN (kiss_board.h), and a REAL bool rather than a no-op: the
// SETTING is what the desktop can hold. The walk taps the control, the value
// changes, the screen repaints, and the frame that gets written comes out
// turned -- sim/sim_main.c reflects it at the one seam that stands for glass.
//
// WHAT THE DESKTOP DOES NOT PROVE, which is most of it, written here because
// this is the stub a reader of the feature arrives at first:
//
//  - Nothing about the three device transforms. board_guition.c's rotating
//    flush, board_ws35.c's MADCTL and touch flags, and camera_spike.c are in
//    neither sim link line (sim/build_sim.sh, sim/build_simapp.sh), so no
//    desktop build compiles a line of any of them.
//  - Nothing about persistence. store_u8 is a no-op under SIMULATOR and
//    kiss_settings_load applies nothing here, so "remembered across reboots"
//    is a hardware verdict rather than a test.
//  - Nothing about the LAYOUT either, and that is the useful half: every
//    geometry gate -- overlapcheck, fitcheck, osdcheck, the coverage checker
//    -- reads the object tree and the string metrics, never the pixels. The
//    flip is applied AFTER layout, so it cannot move one of their numbers.
//    That is why the CONTROL is measured on both canvases and the turn is
//    not: a flip cannot break a lane, by construction.
static bool s_flip;
bool kiss_flip_get(void) { return s_flip; }
void kiss_flip_set(bool on, bool repaint)
{
  s_flip = on;
  // On the device the panel is blacked and the screen invalidated because the
  // glass holds the only copy, now the wrong way up. Here the invalidate is
  // the whole job: it is what makes the next captured frame the turned one.
  if (repaint && lv_screen_active()) lv_obj_invalidate(lv_screen_active());
}
#endif  // !SIMULATOR

// ---------------- entities ----------------
static lv_obj_t *make_sprite(const lv_image_dsc_t *dsc) {
  lv_obj_t *o = lv_image_create(lv_screen_active());
  lv_image_set_src(o, dsc);  // pre-sized sprite -> no runtime scaling (fast path)
  // The default pivot is the top-left corner, so a rotating sprite ORBITS
  // rather than spins. art_unpack_all can leave a descriptor NULL on failure
  // and that stays non-fatal, hence the guard.
  if (dsc) lv_image_set_pivot(o, dsc->header.w / 2, dsc->header.h / 2);
  return o;
}

static lv_obj_t *make_droplet(uint32_t col) {
  lv_obj_t *o = lv_image_create(lv_screen_active());
  lv_image_set_src(o, &img_droplet);
  lv_obj_set_style_image_recolor(o, lv_color_hex(col), 0);
  lv_obj_set_style_image_recolor_opa(o, LV_OPA_COVER, 0);
  return o;
}

// short-lived animated effects
static void anim_scale_cb(void *o, int32_t v) { lv_image_set_scale((lv_obj_t *)o, v); }
static void anim_opa_cb(void *o, int32_t v) { lv_obj_set_style_opa((lv_obj_t *)o, v, 0); }
static void anim_bgopa_cb(void *o, int32_t v) { lv_obj_set_style_bg_opa((lv_obj_t *)o, v, 0); }
static void saver_set_x(void *o, int32_t v) { lv_obj_set_x((lv_obj_t *)o, v); }
static void saver_set_y(void *o, int32_t v) { lv_obj_set_y((lv_obj_t *)o, v); }
static void anim_del_cb(lv_anim_t *a) { lv_obj_delete((lv_obj_t *)a->var); }
static void anim_y_cb(void *o, int32_t v) { lv_obj_set_y((lv_obj_t *)o, v); }

// small "+1" / "COMBO xN" text that drifts up and fades, then self-deletes (Fruit-Ninja juice)
//
// THE COVER NEVER WEARS THE SIGNER'S FACE. IoskeleyMono is the signer's whole
// visual identity now, so a game surface set in it links the "game" to the
// device it is covering for -- the owner called it a giveaway from the bench.
// Every label the game or its screensaver shows stays on stock Montserrat,
// here and at the four sites below (score, game over, best, tap to play).
static void score_popup(int x, int y, const char *txt, uint32_t color) {
  lv_obj_t *l = lv_label_create(lv_screen_active());
  lv_label_set_text(l, txt);
  lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
  lv_obj_set_style_text_font(l, &lv_font_montserrat_28, 0);
  if (x < 6) x = 6;
  if (x > SCREEN_W - 120) x = SCREEN_W - 120;
  if (y < 28) y = 28;
  lv_obj_set_pos(l, x, y);
  lv_anim_t a;
  lv_anim_init(&a); lv_anim_set_var(&a, l);
  lv_anim_set_exec_cb(&a, anim_y_cb);
  lv_anim_set_values(&a, y, y - SY(54));
  lv_anim_set_duration(&a, 600);
  lv_anim_set_ready_cb(&a, anim_del_cb);
  lv_anim_start(&a);
  lv_anim_t b;
  lv_anim_init(&b); lv_anim_set_var(&b, l);
  lv_anim_set_exec_cb(&b, anim_opa_cb);
  lv_anim_set_values(&b, 255, 0);
  lv_anim_set_duration(&b, 560);
  lv_anim_start(&b);
}

// subtle "you earned a life" feedback: pop the gained heart in + a soft green "+1 LIFE"
static void life_gain_fx(lv_obj_t *heart) {
  lv_image_set_pivot(heart, 20, 20);
  lv_anim_t a;
  lv_anim_init(&a); lv_anim_set_var(&a, heart);
  lv_anim_set_exec_cb(&a, anim_scale_cb);
  lv_anim_set_values(&a, 40, 256);                 // strong pop-in with bounce, then settle
  lv_anim_set_duration(&a, 380);
  lv_anim_set_path_cb(&a, lv_anim_path_overshoot);
  lv_anim_start(&a);
  score_popup(SCREEN_W - SX(176), SY(44), "+1 LIFE", 0x8CF09A);
}

static void explosion(float x, float y) {
  lv_obj_t *o = lv_image_create(lv_screen_active());
  lv_image_set_src(o, &img_explosion);
  lv_image_set_pivot(o, 72, 72);
  lv_obj_set_pos(o, (int)x - SX(72), (int)y - SY(72));
  lv_anim_t a;
  lv_anim_init(&a);
  lv_anim_set_var(&a, o);
  lv_anim_set_exec_cb(&a, anim_scale_cb);
  lv_anim_set_values(&a, 90, 320);  // smaller peak -> far fewer pixels to rasterize
  lv_anim_set_duration(&a, 360);
  lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
  lv_anim_start(&a);
  lv_anim_t b;
  lv_anim_init(&b);
  lv_anim_set_var(&b, o);
  lv_anim_set_exec_cb(&b, anim_opa_cb);
  lv_anim_set_values(&b, 255, 0);
  lv_anim_set_duration(&b, 360);
  lv_anim_set_ready_cb(&b, anim_del_cb);
  lv_anim_start(&b);
}

static void screen_flash(uint32_t col) {
  lv_obj_t *f = lv_obj_create(lv_screen_active());
  lv_obj_remove_style_all(f);
  lv_obj_set_size(f, SCREEN_W, SCREEN_H);
  lv_obj_set_pos(f, 0, 0);
  lv_obj_set_style_bg_color(f, lv_color_hex(col), 0);
  lv_obj_set_style_bg_opa(f, 150, 0);
  lv_anim_t a;
  lv_anim_init(&a);
  lv_anim_set_var(&a, f);
  lv_anim_set_exec_cb(&a, anim_bgopa_cb);
  lv_anim_set_values(&a, 150, 0);
  lv_anim_set_duration(&a, 260);
  lv_anim_set_ready_cb(&a, anim_del_cb);
  lv_anim_start(&a);
}

// juicy splash at the cut: a recolored splat that fades out.
// NOTE: fade-only (no scale animation) on purpose - image scaling is the most
// expensive LVGL op and was the main cause of swipe lag.
static void juice_splat(float x, float y, uint32_t col) {
  lv_obj_t *o = lv_image_create(lv_screen_active());
  lv_image_set_src(o, &img_splat);  // 100px, white -> recolored to juice
  lv_obj_set_style_image_recolor(o, lv_color_hex(col), 0);
  lv_obj_set_style_image_recolor_opa(o, LV_OPA_COVER, 0);
  lv_obj_set_pos(o, (int)x - SX(50), (int)y - SY(50));
  lv_anim_t b;
  lv_anim_init(&b);
  lv_anim_set_var(&b, o);
  lv_anim_set_exec_cb(&b, anim_opa_cb);
  lv_anim_set_values(&b, 240, 0);
  lv_anim_set_duration(&b, 240);
  lv_anim_set_ready_cb(&b, anim_del_cb);
  lv_anim_start(&b);
}

static ent_t *alloc_ent(void) {
  for (int i = 0; i < MAX_ENT; i++)
    if (!s_ent[i].active) return &s_ent[i];
  return NULL;
}

// Rotation is the expensive path on this build (LV_DRAW_SW_ASM_NONE: scalar
// C rotate, and a ~41% bigger invalidation box than the upright blit). Two
// things keep it affordable. Angle is quantized to 15 degrees, so a fruit
// spinning at 5 deg/frame only forces a re-render every third frame instead
// of every frame. And av is zero for droplets, so the spray -- by far the
// most numerous entity -- never takes the path at all.
// Tumbling WHOLE fruit is off, and this is the measurement that turned it off.
// A non-zero rotation puts an image on LVGL's transform path for every redraw,
// not just for the redraws where the angle changed, so SPIN_STEP cannot buy it
// back. On the board, with the 16ms physics tick instrumented:
//
//   spin on   27.8 ticks/s, 38.2ms mean gap, 69ms worst, 23 late ticks/s
//   spin off  58.0 ticks/s, 16.5ms mean gap, 24ms worst,  0 late ticks/s
//
// Half the physics rate, and it compounds: a fruit takes twice as long in wall
// clock to finish its arc, so twice as many are alive, so it gets slower again.
// The bench reported it as lag three times before this was measured properly.
// The earlier flush-throughput number said rotation was free -- it was measuring
// bandwidth, which was saturated either way, and could not see the frames.
//
// Halves came off it too, on the next measurement. Keeping the cut direction
// cost 3 ticks/s on average and, worse, 9 off the FLOOR: 42.0 mean and 24 worst
// second with them flat against 39.0 and 15 with them angled, under a finger
// that never stops cutting. A seam that always runs vertical is a smaller loss
// than a blade that stalls for a tenth of a second.
#ifndef KISS_GAME_SPIN
#define KISS_GAME_SPIN 0
#endif
#define SPIN_STEP 15

static void place(ent_t *e) {
  if (!e->obj) return;
  lv_obj_set_pos(e->obj, (int)e->x - e->size / 2, (int)e->y - e->size / 2);
  if (!KISS_GAME_SPIN) return;   // nothing is on LVGL's transform path
  if (e->av == 0.0f) return;
  int16_t q = (int16_t)(((int)e->rot / SPIN_STEP) * SPIN_STEP);
  if (q == e->rot_q) return;               // same step: nothing to redraw
  e->rot_q = q;
  lv_image_set_rotation(e->obj, (int32_t)q * 10);   // LVGL takes 0.1 deg
}

static void clear_all(void) {
  for (int i = 0; i < MAX_ENT; i++) {
    if (s_ent[i].active && s_ent[i].obj) lv_obj_delete(s_ent[i].obj);
    s_ent[i].active = false;
    s_ent[i].obj = NULL;
  }
}

// Difficulty steps up GENTLY every 50 points (one small notch per milestone, +10% each),
// reaching full only at 500. Easy early; never crazy-hard right away. Keyed to score so it
// tracks the milestones the player sees, but the steps are small enough that combos (which
// inflate the score) can't spike it.
static float diff_progress(void) {
  int lvl = s_score / 50;
  if (lvl > 10) lvl = 10;
  return lvl / 10.0f;
}

// Both halves of "it gets harder" that a player actually SEES: how fast a
// fruit is thrown, and how hard it is pulled back down. The first fruit of a
// run floats up in a slow readable arc at 15..18 px a tick against 0.35
// gravity; by the end it is 20..27 against the full 0.5, which is where the
// game has always been. Only the top of the launch range used to move, so a
// fresh run opened at full speed and the ramp was invisible -- the owner read
// that off the bench as "shouldn't it start kinda slow".
//
// Apex is deliberately roughly constant across the ramp. What changes is the
// TIME the fruit spends in the air, which is the part that reads as difficulty.
// Scaled to the canvas: a throw's apex goes with the SQUARE of its speed, so
// the 3.5in's 320px canvas takes root(2/3) of the wide speed to put the same
// arc on its glass instead of throwing fruit off the top where nothing can
// cut them.
//
// The 7in scales the WHOLE throw instead, the way SX and SY scale its
// screens: every speed, pull, lane and wave position in the game is a length
// in the 4.3in's pixels. Left unscaled there, an apple thrown at 15..18 px a
// tick peaked at 0.32..0.56 of the 600 px height where the 4.3in's peaks at
// 0.46..0.75 of 480, and the slowest watermelon topped out with its bottom
// edge on the glass's. Speed and pull scaled by the same 1.25 scale the apex
// by 1.25, because it is v*v/2g, and leave the time to the top alone, because
// that is v/g: the same arc in proportion, in the same number of ticks.
// Across, 1.28 does the same for the reach. Bare on the other two boards, so
// they preprocess to the tokens they always did. That is safe only because
// every use below is a whole operand where it lands: a literal, a name, a
// product, or the whole right side of an assignment.
#if KISS_NARROW || KISS_DESIGN_CANVAS
#define THROW_X(v) v
#define THROW_Y(v) v
#else
#define THROW_X(v) SX(v)
#define THROW_Y(v) SY(v)
#endif
static int launch_speed(float p) {
#if KISS_NARROW
  return (int)(rnd_range(15 + (int)(p * 5), 18 + (int)(p * 9)) * 0.8165f);
#else
  return rnd_range(15 + (int)(p * 5), 18 + (int)(p * 9));
#endif
}
static float fruit_gravity(float p) { return THROW_Y(GRAVITY * (0.70f + 0.30f * p)); }

// Uniform rnd() produces visible runs (e.g. three oranges in a row). Pick a
// fruit that differs from the last two -> feels varied without being rigged.
static int pick_fruit(void) {
  static int last1 = -1, last2 = -1;
  int idx;
  do { idx = (int)rnd(NUM_DEFS - 1); } while (idx == last1 || idx == last2);  // never the bomb
  last2 = last1; last1 = idx;
  return idx;
}

// Keep objects spawned in the same wave horizontally separated, so a fruit can never
// ride directly behind a bomb for its whole arc (they may still cross paths). Reset per wave.
static float s_wave_x[8];
static int s_wave_xn;
static float pick_spawn_x(void) {
  float x = rnd_range(THROW_X(70), SCREEN_W - THROW_X(70));
  for (int tries = 0; tries < 10; tries++) {
    bool ok = true;
    for (int i = 0; i < s_wave_xn; i++)
      if (fabsf(x - s_wave_x[i]) < THROW_X(96.0f)) { ok = false; break; }  // lanes >= 96px apart in the 4.3in's pixels
    if (ok) break;
    x = rnd_range(THROW_X(70), SCREEN_W - THROW_X(70));
  }
  if (s_wave_xn < 8) s_wave_x[s_wave_xn++] = x;
  return x;
}

// Split out so a wave pattern can place its own throw instead of taking the
// one random lane spawn_fruit_idx picks.
// The renderer's budget, measured on the board: the spawn period was swept
// from 900ms down to 130ms while the 16ms physics tick was logged against the
// live fruit count.
//
//   1..5 fruit   57 ticks/s   17ms mean      full speed
//   6..7         46           21ms
//   8            37           27ms
//   12           28           35ms
//   18           19           54ms
//   28 (pool)    10           100ms          unplayable
//
// That sweep had nobody CUTTING, which was the flaw in it. Repeated with a
// synthetic finger sweeping the play area, so halves and juice are on screen
// where they belong, the same curve turns out to be about TOTAL entities and
// not fruit:
//
//   1..4 entities   43..51 ticks/s
//   5..7            29..32
//   8..10           23..31
//
// A slice adds two halves and a juice drop to whatever fruit are already up,
// so a cap of five fruit is a screen of eight or nine things and half the tick
// rate. Four fruit, and one juice drop instead of two on a fruit that already
// throws two halves, keeps the usual case inside the fast band.
//
// Sprites are alpha blended in scalar C on this build (LV_DRAW_SW_ASM_NONE),
// so every entity costs real CPU per frame and there is no tuning of waves or
// speeds that gets it back. The cap goes here, where every fruit is born.
#define MAX_LIVE_FRUIT 4

static int live_fruit(void) {
  int n = 0;
  for (int i = 0; i < MAX_ENT; i++)
    if (s_ent[i].active && s_ent[i].kind == K_FRUIT) n++;
  return n;
}

// vx and vy are in the 4.3in's pixels a tick, like every throw that calls
// this, and are scaled to the canvas here, where every fruit is born. x is
// the canvas's own already: each caller places it against SCREEN_W.
static void spawn_fruit_at(int idx, bool gold, float x, float vx, float vy) {
  // The bomb is the threat, so it always gets its slot. Fruit are what flood.
  if (!DEFS[idx].bomb && live_fruit() >= MAX_LIVE_FRUIT) return;
  ent_t *e = alloc_ent();
  if (!e) return;
  const def_t *d = &DEFS[idx];
  e->active = true;
  e->kind = K_FRUIT;
  e->bomb = d->bomb;
  e->gold = gold;
  e->defi = idx;
  e->size = d->size;
  e->x = x;
  e->y = SCREEN_H + d->size;
  e->vx = THROW_X(vx);
  e->vy = THROW_Y(vy);
  e->rot = (float)rnd(360);
  e->av = (float)rnd_range(-d->spin, d->spin);
  if (e->av == 0.0f) e->av = 1.0f;
  e->rot_q = INT16_MIN;
  e->obj = make_sprite(d->whole);
  if (gold) {
    lv_obj_set_style_image_recolor(e->obj, lv_color_hex(0xFFD23A), 0);
    lv_obj_set_style_image_recolor_opa(e->obj, 150, 0);
  }
  place(e);
}

static void spawn_fruit_idx(int idx) {
  float p = diff_progress();  // arcs get a little faster/wider as the game goes on (gentle, smooth)
  const def_t *d = &DEFS[idx];
  float vx = (rnd_range(0, 100 + (int)(p * 50)) - (50 + (int)(p * 25))) / 26.0f;  // tighter spread -> fruit stay on screen
  float vy = -(float)(launch_speed(p) + d->lift);
  spawn_fruit_at(idx, false, pick_spawn_x(), vx, vy);
}

static void spawn_half(const lv_image_dsc_t *dsc, int size, float x, float y,
                       float vx, float vy, float rot, float av) {
  ent_t *e = alloc_ent();
  if (!e) return;
  e->active = true;
  e->kind = K_HALF;
  e->bomb = false;
  e->gold = false;
  e->size = size;
  e->x = x;
  e->y = y;
  e->vx = vx;
  e->vy = vy;
  e->rot = rot;
  e->av = av;
  e->rot_q = INT16_MIN;                    // force the first apply
  e->obj = make_sprite(dsc);
  place(e);
}

static void spawn_juice(float x, float y, uint32_t col, int n) {
  for (int i = 0; i < n; i++) {
    ent_t *e = alloc_ent();
    if (!e) return;
    float a = rnd(628) / 100.0f, sp = rnd_range(8, 16);  // faster spray = reads as a burst, clears quickly
    e->active = true;
    e->kind = K_JUICE;
    e->bomb = false;
    e->gold = false;
    e->rot = 0.0f;
    e->av = 0.0f;                          // droplets never take the rotate path
    e->rot_q = 0;
    e->size = SX(16);                      // the droplet's edge, baked per board
    e->x = x;
    e->y = y;
    // In the 4.3in's pixels a tick, like the debris pull that brings it
    // down. Left unscaled against that scaled pull, the 7in's spray rose
    // to about 0.63 of the share of the glass it reaches on the 4.3in.
    e->vx = THROW_X(cosf(a) * sp);
    e->vy = THROW_Y(sinf(a) * sp - 3.0f);
    e->obj = make_droplet(col);
    place(e);
  }
}

static void update_hearts(void) {
  for (int i = 0; i < 3; i++)
    lv_image_set_src(s_hearts[i], i < s_lives ? &img_heart : &img_heart_empty);
}

// The home page's three small words: "fingerprint" under the chip, "theme"
// and the theme's name in the corner. The caption rung everywhere but the
// 5in, where even two rungs up they came off the glass as tiny beside a page
// of 34 px words ("make it bigger or proportional to everything else"), so
// that board sets them at the size of the page's other words.
#if defined(KISS_BOARD_WS5)
#define home_small_font() wt_font23()
#elif defined(KISS_BOARD_GUITION) || defined(KISS_BOARD_WS35) || \
      defined(KISS_BOARD_JC1060) || defined(KISS_BOARD_WS43)
#define home_small_font() wt_font14()
#else
#error "main.c: no size for the home page's small words on this board"
#endif

// The game over card's live rows. On the 3.5in they are pixels, one stack with
// the card gameover_mock.py draws there: at the scaled 48 px the score sat on
// the card's rule and the 28 px BEST ran through its bottom border, and the
// NEW BEST ribbon lay across the card's top. The score steps down to 40 px
// (digits 153..181 over the rule at 188), BEST takes 195..215 of a card that
// ends at 226, and the ribbon rides 60..116, clear of the title and the card.
// The in-game score: 40 px on the 4.3in and the 3.5in. The 7in and the 5in set
// their type a rung up and 48, the largest built-in face, is that rung here.
// The game-over number below is already 48 on the wide boards and has no rung
// above it.
#if defined(KISS_BOARD_JC1060) || defined(KISS_BOARD_WS5)
#define HUD_SCORE_FONT (&lv_font_montserrat_48)
#elif defined(KISS_BOARD_GUITION) || defined(KISS_BOARD_WS35) || defined(KISS_BOARD_WS43)
#define HUD_SCORE_FONT (&lv_font_montserrat_40)
#else
#error "main.c: no in-game score size for this board"
#endif
#if KISS_NARROW
#define OVER_NUM_FONT  (&lv_font_montserrat_40)
#define OVER_NUM_Y     145
#define OVER_BEST_Y    190
#define OVER_RIBBON_Y  60
#else
#define OVER_NUM_FONT  (&lv_font_montserrat_48)
#define OVER_NUM_Y     SY(240)
#define OVER_BEST_Y    SY(316)
#define OVER_RIBBON_Y  SY(128)
#endif

static void show_game_over(void) {
  s_state = ST_OVER;
  s_frenzy_ms = 0;
  bool newbest = s_score > s_best;
  if (newbest) {
    // Written only on a new best, which is rare enough to add no meaningful
    // wear to the partition that also holds the KEEP seed.
    s_best = s_score;
    kiss_game_best_store((uint16_t)(s_score > 65535 ? 65535 : s_score));
  }
  clear_all();
  s_trail_count = 0;
  lv_obj_add_flag(s_blade, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(s_blade_glow, LV_OBJ_FLAG_HIDDEN);
  lv_label_set_text_fmt(s_over_lbl, "%d", s_score);
  lv_label_set_text_fmt(s_best_lbl, "BEST  %d", s_best);
  lv_obj_align(s_over_lbl, LV_ALIGN_TOP_MID, 0, OVER_NUM_Y);   // re-center for digit count (landscape card)
  lv_obj_align(s_best_lbl, LV_ALIGN_TOP_MID, 0, OVER_BEST_Y);
  if (newbest) lv_obj_clear_flag(s_newbest, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(s_newbest, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(s_over_panel);
  lv_obj_clear_flag(s_over_panel, LV_OBJ_FLAG_HIDDEN);
}

static void start_game(void) {
  clear_all();
  s_trail_count = 0;
  saver_hide();
  s_idle_ms = 0;
  s_score = 0;
  s_lives = 3;
  s_combo_n = 0;      // an open window at game over would pay out on the next
  s_frenzy_ms = 0;
  s_wave_rest = 0;
  s_life_milestone = 0;
  s_state = ST_PLAY;
  if (s_spawn_timer) lv_timer_set_period(s_spawn_timer, 800);  // back to easy for a fresh run
  lv_label_set_text(s_score_lbl, "0");
  update_hearts();
  lv_obj_add_flag(s_menu_panel, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(s_over_panel, LV_OBJ_FLAG_HIDDEN);
  lv_obj_clear_flag(s_score_lbl, LV_OBJ_FLAG_HIDDEN);
  for (int i = 0; i < 3; i++) lv_obj_clear_flag(s_hearts[i], LV_OBJ_FLAG_HIDDEN);
}

#ifdef SIMULATOR
// Is a round of Fruit Island running. The walk asks because the corner
// shortcut has to stop start_game() as well as answer the pair: a first tap
// that launched a round would leave ST_MENU before the second tap arrived, and
// the collector is skipped in ST_PLAY. That is a state, not a picture -- the
// HUD's score is a label reading "0" on a screen where nothing else is written,
// so a frame check would pass on an empty menu too.
bool sim_game_playing(void) { return s_state == ST_PLAY; }
#endif

// menu intro: the logo letters (each carrying its own shadow) drop in from above,
// staggered left->right, and land with an overshoot bounce; the accent fruit then
// hop up into place and keep floating gently (the only idle motion on the menu)
static void logo_y_cb(void *var, int32_t v) { lv_obj_set_y((lv_obj_t *)var, v); }
static void fruit_hop_done(lv_anim_t *a) {
  lv_obj_t *o = (lv_obj_t *)a->var;
  int i = 0;
  while (i < MENU_FRUIT_N && s_menu_fruit[i] != o) i++;
  if (i >= MENU_FRUIT_N) return;
  // hand off to the idle drift: slow two-axis float like the screensaver fruit
  // (y and x periods deliberately co-prime-ish so the path never looks scripted)
  lv_anim_t f;
  lv_anim_init(&f);
  lv_anim_set_var(&f, o);
  lv_anim_set_exec_cb(&f, logo_y_cb);
  lv_anim_set_values(&f, menu_fruit_y[i], menu_fruit_y[i] - SY(12));
  lv_anim_set_duration(&f, 2600 + i * 300);
  lv_anim_set_reverse_duration(&f, 2600 + i * 300);
  lv_anim_set_repeat_count(&f, LV_ANIM_REPEAT_INFINITE);
  lv_anim_set_path_cb(&f, lv_anim_path_ease_in_out);
  lv_anim_start(&f);
  lv_anim_set_exec_cb(&f, saver_set_x);
  lv_anim_set_values(&f, menu_fruit_x[i] - SX(7), menu_fruit_x[i] + SX(7));
  lv_anim_set_duration(&f, 3400 + i * 370);
  lv_anim_set_reverse_duration(&f, 3400 + i * 370);
  lv_anim_start(&f);
  s_menu_idle_drift = true;
}

// Stop the idle drift once the menu is not the screen being looked at.
//
// These two animations are LV_ANIM_REPEAT_INFINITE and nothing ever ended them,
// so the four fruit went on floating under the home, the wizard and every
// sub-screen for the whole session. A moving object under an opaque screen is
// not free: LVGL invalidates the rect it vacated, recomposites it with whatever
// is on top, and rot_flush pushes the result to the panel.
//
// On the seed entropy screen that is not merely wasteful, it is the bug. Fruit 0
// and 2 sit at x 150 and 172, inside the preview column at x 48..348, so ~15
// times a second a 93x92 patch of the LAYOUT was being stamped over the live
// camera picture -- the black box crawling across the video. Measured with
// KISS_FLUSH_STATS: 16, 18 and 10 preview hits per second while streaming, and
// the hit rects were these fruit's exact drift ranges.
//
// It also cost every other screen in the product a repaint it never used: the
// idle flush rate sat at 28-40/s on signer screens with nothing animating.
//
// Only the stop lives here. Every path back to the menu already runs
// menu_intro(), which deletes any surviving drift and starts it again, so this
// stays a one-sided change.
static void menu_idle_drift_stop(void) {
  if (!s_menu_idle_drift) return;
  for (int i = 0; i < MENU_FRUIT_N; i++)
    if (s_menu_fruit[i]) lv_anim_delete(s_menu_fruit[i], NULL);
  s_menu_idle_drift = false;
}
static void menu_intro(void) {
  for (int i = 0; i < LOGO_LT_N; i++) {
    if (!s_logo_lt[i]) return;
    lv_obj_set_y(s_logo_lt[i], logo_lt_y[i] - SY(320));  // park off-screen until its delay is up
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_logo_lt[i]);
    lv_anim_set_exec_cb(&a, logo_y_cb);
    lv_anim_set_values(&a, logo_lt_y[i] - SY(320), logo_lt_y[i]);
    // Half length on the 3.5in's SPI panel, fruit and all (WT_MOTION_MS).
    lv_anim_set_duration(&a, WT_MOTION_MS(420));
    lv_anim_set_delay(&a, WT_MOTION_MS(40 + i * 55));
    lv_anim_set_path_cb(&a, lv_anim_path_overshoot);
    lv_anim_start(&a);
  }
  for (int i = 0; i < MENU_FRUIT_N; i++) {           // fruit wait for the last letter to land
    if (!s_menu_fruit[i]) return;
    lv_anim_delete(s_menu_fruit[i], NULL);           // stop a previous run's idle drift
    lv_obj_set_x(s_menu_fruit[i], menu_fruit_x[i]);
    lv_obj_set_y(s_menu_fruit[i], menu_fruit_y[i] + SY(26));
    lv_obj_set_style_opa(s_menu_fruit[i], 0, 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_menu_fruit[i]);
    lv_anim_set_exec_cb(&a, logo_y_cb);
    lv_anim_set_values(&a, menu_fruit_y[i] + SY(26), menu_fruit_y[i]);
    lv_anim_set_duration(&a, WT_MOTION_MS(300));
    lv_anim_set_delay(&a, WT_MOTION_MS(1060 + i * 90));
    lv_anim_set_path_cb(&a, lv_anim_path_overshoot);
    lv_anim_set_ready_cb(&a, fruit_hop_done);
    lv_anim_start(&a);
    lv_anim_set_ready_cb(&a, NULL);
    lv_anim_set_exec_cb(&a, anim_opa_cb);
    lv_anim_set_values(&a, 0, 255);
    lv_anim_set_duration(&a, WT_MOTION_MS(220));
    lv_anim_set_path_cb(&a, lv_anim_path_linear);
    lv_anim_start(&a);
  }
}

// Back to the FRUIT ISLAND menu (from game over): lets you retry the KISS draw without
// having to play a whole round — a stray tap at game over lands here, not in a new game.
static void go_menu(void) {
  clear_all();
  s_trail_count = 0;
  s_state = ST_MENU;
  lv_obj_add_flag(s_over_panel, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(s_score_lbl, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(s_blade, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(s_blade_glow, LV_OBJ_FLAG_HIDDEN);
  for (int i = 0; i < 3; i++) lv_obj_add_flag(s_hearts[i], LV_OBJ_FLAG_HIDDEN);
  lv_obj_clear_flag(s_menu_panel, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(s_menu_panel);
  menu_intro();
}

static void lose_life(void) {
  if (s_lives > 0) s_lives--;
  update_hearts();
  if (s_lives == 0) show_game_over();
}

// quick damped screen shake (whole screen translates; black edges hide the gap)
static void anim_shake_cb(void *var, int32_t t) {
  (void)var;
  float p = t / 1000.0f, amp = 8.0f * (1.0f - p);
  lv_obj_t *scr = lv_screen_active();
  lv_obj_set_style_translate_x(scr, (int)(sinf(p * 31.4f) * amp), 0);
  lv_obj_set_style_translate_y(scr, (int)(cosf(p * 25.1f) * amp * 0.6f), 0);
}
static void anim_shake_done(lv_anim_t *a) {
  (void)a;
  lv_obj_t *scr = lv_screen_active();
  lv_obj_set_style_translate_x(scr, 0, 0);
  lv_obj_set_style_translate_y(scr, 0, 0);
}
static void screen_shake(void) {
  lv_anim_t a;
  lv_anim_init(&a);
  lv_anim_set_var(&a, lv_screen_active());
  lv_anim_set_exec_cb(&a, anim_shake_cb);
  lv_anim_set_values(&a, 0, 1000);
  lv_anim_set_duration(&a, 280);
  lv_anim_set_ready_cb(&a, anim_shake_done);
  lv_anim_start(&a);
}

static void slice(ent_t *e, float bdx, float bdy) {
  if (e->bomb) {
    explosion(e->x, e->y);
    screen_flash(0xFF5A00);
    screen_shake();
    if (e->obj) lv_obj_delete(e->obj);
    e->obj = NULL;
    e->active = false;
    lose_life();  // bomb: real explosion burst + flash + shake, costs a life
    return;
  }
  const def_t *dd = &DEFS[e->defi];
  if (lv_tick_elaps(s_combo_t) > COMBO_MS) s_combo_n = 0;   // window lapsed
  s_combo_n++;
  s_combo_t = lv_tick_get();
  s_combo_x = e->x; s_combo_y = e->y;
  int pts = e->gold ? 5 : dd->points;
  s_score += pts;
  { char b[8]; snprintf(b, sizeof b, "+%d", pts);
    score_popup((int)e->x - SX(6), (int)e->y - SY(24), b,
                e->gold ? 0xFFD23A : 0xFFFFFF); }
  lv_label_set_text_fmt(s_score_lbl, "%d", s_score);
  if (s_score / 50 > s_life_milestone) {       // every 50 pts: earn a life back (handles combo jumps)
    s_life_milestone = s_score / 50;
    if (s_lives < 3) {
      s_lives++;
      update_hearts();
      life_gain_fx(s_hearts[s_lives - 1]);     // subtle heart pop, not a screen flash
    }
  }
  if (e->gold) {
    s_frenzy_ms = FRENZY_MS;
    screen_flash(0xFFD23A);
    score_popup(SCREEN_W/2 - SX(110), SCREEN_H/2 - SY(40), "FRENZY!", 0xFFD23A);
  }
  const def_t *d = &DEFS[e->defi];
  juice_splat(e->x, e->y, d->juice);  // big juicy splash on every slice
  if (d->burst) {
    spawn_juice(e->x, e->y, d->juice, 3);  // cherries/grapes: burst, no halves
  } else {
    // The cut face lines up with the stroke and the halves separate across
    // it, carrying the parent's momentum: a fruit cut at the top of its arc
    // now drops apart instead of relaunching itself sideways.
    // Blade angle, less the quarter turn the art already carries: hl and hr
    // are the LEFT and RIGHT of an upright fruit, so an unrotated pair is
    // itself a vertical cut. Rotating by the raw blade angle -- which is what
    // this was -- puts the seam across the stroke instead of along it, and a
    // vertical swipe came apart with a horizontal seam.
    float ang = atan2f(bdy, bdx) * 57.29578f - 90.0f;
    float nx = -bdy, ny = bdx;                  // unit normal to the cut
    const float SEP = 7.0f;
    spawn_half(d->hl, d->hsize, e->x - nx*6, e->y - ny*6,
               e->vx - THROW_X(nx*SEP), e->vy*0.6f - THROW_Y(ny*SEP),
               ang, -(float)rnd_range(2, 5));
    spawn_half(d->hr, d->hsize, e->x + nx*6, e->y + ny*6,
               e->vx + THROW_X(nx*SEP), e->vy*0.6f + THROW_Y(ny*SEP),
               ang,  (float)rnd_range(2, 5));
    spawn_juice(e->x, e->y, d->juice, 1);   // it already threw two halves
  }
  if (e->obj) lv_obj_delete(e->obj);
  e->obj = NULL;
  e->active = false;
}

static float seg_dist(float ax, float ay, float bx, float by, float px, float py) {
  float dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
  float t = l2 > 0 ? ((px - ax) * dx + (py - ay) * dy) / l2 : 0;
  t = t < 0 ? 0 : (t > 1 ? 1 : t);
  float ex = px - (ax + t * dx), ey = py - (ay + t * dy);
  return sqrtf(ex * ex + ey * ey);
}

static bool seg_cross(float ax, float ay, float bx, float by,
                      float cx, float cy, float dx, float dy) {
  float d1 = (bx-ax)*(cy-ay) - (by-ay)*(cx-ax);
  float d2 = (bx-ax)*(dy-ay) - (by-ay)*(dx-ax);
  float d3 = (dx-cx)*(ay-cy) - (dy-cy)*(ax-cx);
  float d4 = (dx-cx)*(by-cy) - (dy-cy)*(bx-cx);
  return ((d1 > 0) != (d2 > 0)) && ((d3 > 0) != (d4 > 0));
}

// Distance between two segments. Crossing is the case that matters and the
// endpoint minimum gets it badly wrong (it can report half a fruit width
// for two segments that plainly intersect), so it is tested separately.
static float seg_seg_dist(float ax, float ay, float bx, float by,
                          float cx, float cy, float dx, float dy) {
  if (seg_cross(ax, ay, bx, by, cx, cy, dx, dy)) return 0.0f;
  float m = seg_dist(ax, ay, bx, by, cx, cy), t;
  t = seg_dist(ax, ay, bx, by, dx, dy); if (t < m) m = t;
  t = seg_dist(cx, cy, dx, dy, ax, ay); if (t < m) m = t;
  t = seg_dist(cx, cy, dx, dy, bx, by); if (t < m) m = t;
  return m;
}

// Below this much ink over the live trail the blade is not moving and must
// not cut. Without it a resting finger is an armed blade and fruit die on
// it -- which is most of why slicing felt like nothing. Measured over the
// WHOLE trail, not one segment: one segment is a single frame and rounds
// to noise at 60Hz.
#define SLICE_MIN_TRAVEL 22.0f

// Takes `pressed` because the blade outlives the finger: on release
// update_blade drains ONE trail point per frame, so for the next two or
// three frames the survivors are still a real, full-length edge and the
// travel gate cannot suppress them -- that ink is genuine. Measured at one
// cut per four hundred strokes on the walk's own stroke, in this code and
// in the code before it. A blade with no finger on it is the same defect as
// a blade under a still one.
static void check_slices(bool pressed) {
  if (!pressed) return;
  int n = s_trail_count;
  if (n < 2) return;

  float travel = 0;
  for (int i = 1; i < n; i++) {
    float dx = (float)(s_trail[i].x - s_trail[i-1].x);
    float dy = (float)(s_trail[i].y - s_trail[i-1].y);
    travel += sqrtf(dx*dx + dy*dy);
  }
  if (travel < SLICE_MIN_TRAVEL) return;

  // Cut angle: the newest segment, normalized. Everything downstream --
  // which way the halves separate, which way the cut face points -- comes
  // from this, and it is the thing the old code threw away.
  float bdx = (float)(s_trail[n-1].x - s_trail[n-2].x);
  float bdy = (float)(s_trail[n-1].y - s_trail[n-2].y);
  float bl = sqrtf(bdx*bdx + bdy*bdy);
  if (bl < 0.001f) { bdx = 1.0f; bdy = 0.0f; } else { bdx /= bl; bdy /= bl; }

  for (int i = 0; i < MAX_ENT; i++) {
    ent_t *e = &s_ent[i];
    if (!e->active || e->kind != K_FRUIT) continue;
    float r = e->size / 2.0f + 4.0f;
    // Sweep BOTH bodies. Trail entries are consecutive frames (update_blade
    // drops from the front, so the survivors stay adjacent), so trail index
    // k was sampled n-1-k frames ago and the fruit was that many frames of
    // its own velocity back up its arc.
    bool hit = false;
    for (int s = 1; s < n && !hit; s++) {
      float a0 = (float)(n - s), a1 = (float)(n - 1 - s);
      float fx0 = e->x - e->vx * a0, fy0 = e->y - e->vy * a0;
      float fx1 = e->x - e->vx * a1, fy1 = e->y - e->vy * a1;
      if (seg_seg_dist((float)s_trail[s-1].x, (float)s_trail[s-1].y,
                       (float)s_trail[s].x,   (float)s_trail[s].y,
                       fx0, fy0, fx1, fy1) < r) hit = true;
    }
    if (hit) slice(e, bdx, bdy);
  }
}

static bool read_touch(int *x, int *y) { return platform_read_touch(x, y); }

#if KISS_BLADE_LANDING
// A NEW STROKE STARTS WHERE THE FINGER LANDED. The blade is fed one point per
// pass, the newest the sampler holds, so whatever the finger did between
// landing and the first pass never reaches it: that pass draws no segment, and
// the first segment tested starts wherever the finger had got to by then. A
// swipe that lands ON a fruit starts past it. The landing point stands in for
// the pass before, which is what check_slices assumes of the point behind the
// newest, and the fruit is swept back one tick to meet it.
//
// Dropping what was left of the last stroke is the other half. After a lift
// update_blade drains one point per pass, and a new press appended to those
// joined the two strokes with a segment nobody drew, which cut whatever lay
// between them, the bomb included. The fewer passes a board runs a second, the
// more of the old trail a quick second swipe still finds there.
static void blade_land(void) {
  int ox, oy;
  s_trail_count = 0;
  if (platform_touch_origin(&ox, &oy)) {
    s_trail[0].x = ox;
    s_trail[0].y = oy;
    s_trail_count = 1;
  }
}
#endif

static void update_blade(int tx, int ty, bool pressed) {
  if (pressed) {
    if (s_trail_count < TRAIL_LEN) {
      s_trail[s_trail_count].x = tx;
      s_trail[s_trail_count].y = ty;
      s_trail_count++;
    } else {
      for (int i = 1; i < TRAIL_LEN; i++) s_trail[i - 1] = s_trail[i];
      s_trail[TRAIL_LEN - 1].x = tx;
      s_trail[TRAIL_LEN - 1].y = ty;
    }
  } else if (s_trail_count > 0) {
    for (int i = 1; i < s_trail_count; i++) s_trail[i - 1] = s_trail[i];
    s_trail_count--;
  }
  // Drop oldest points while the blade is longer than the cap. Without this, a
  // dropped frame spaces touch samples farther apart -> bigger blade -> slower
  // still: lag feeding on itself. Capping length bounds the worst-case redraw box.
  while (s_trail_count > 2) {
    lv_value_precise_t dx = s_trail[s_trail_count - 1].x - s_trail[0].x;
    lv_value_precise_t dy = s_trail[s_trail_count - 1].y - s_trail[0].y;
    if (dx * dx + dy * dy <= (lv_value_precise_t)BLADE_MAX_SPAN * BLADE_MAX_SPAN) break;
    for (int i = 1; i < s_trail_count; i++) s_trail[i - 1] = s_trail[i];
    s_trail_count--;
  }
#if KISS_GAME_CATCHUP
}

// The two lines follow the trail once per game_tick, after its last step.
// Moved per step, each would invalidate a box per step, and LVGL repaints the
// whole screen once a frame holds more than 32 boxes (LV_INV_BUF_SIZE).
static void blade_show(void) {
#endif
  if (s_trail_count >= 2) {
    // lv_line sizes its object as the bbox of its points measured FROM the object's
    // (0,0). Our trail holds absolute screen coords, so the object stretched from the
    // top-left corner to the blade tip -> a huge phantom rect redrawn every frame (the
    // real swipe-lag cause). Fix: offset the points to a local origin and move the
    // object there, so the invalidation is just the tight blade box.
    lv_value_precise_t minx = s_trail[0].x, miny = s_trail[0].y;
    for (int i = 1; i < s_trail_count; i++) {
      if (s_trail[i].x < minx) minx = s_trail[i].x;
      if (s_trail[i].y < miny) miny = s_trail[i].y;
    }
    static lv_point_precise_t local[TRAIL_LEN];
    for (int i = 0; i < s_trail_count; i++) {
      local[i].x = s_trail[i].x - minx;
      local[i].y = s_trail[i].y - miny;
    }
    lv_obj_set_pos(s_blade_glow, (int32_t)minx, (int32_t)miny);
    lv_obj_set_pos(s_blade, (int32_t)minx, (int32_t)miny);
    lv_line_set_points(s_blade_glow, local, s_trail_count);
    lv_line_set_points(s_blade, local, s_trail_count);
    lv_obj_clear_flag(s_blade_glow, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_blade, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(s_blade_glow, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_blade, LV_OBJ_FLAG_HIDDEN);
  }
}

// idle attract mode: gorgeous fruit drift up over the sunset backdrop; any touch wakes it.
static void saver_show(void) {
  if (s_saver_on) return;
  s_saver_on = true;
  // backdrop first: hide menu/over, bring the static backdrop up...
  lv_obj_add_flag(s_menu_panel, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(s_over_panel, LV_OBJ_FLAG_HIDDEN);
  lv_obj_clear_flag(s_saver, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(s_saver);
  // ...then float the fruit as children of the SCREEN (scroll-disabled), NOT the backdrop image
  // (animated children on an lv_image were making the whole thing drift up/down).
  lv_obj_t *scr = lv_screen_active();
  for (int i = 0; i < SAVER_N; i++) {
    lv_obj_t *f = lv_image_create(scr);
    lv_image_set_src(f, DEFS[pick_fruit()].whole);  // varied fruit, never the bomb, no triple-repeats
    int bx = rnd_range(24, SCREEN_W - 96);
    lv_obj_set_pos(f, bx, SCREEN_H + SY(60));
    s_saver_fruit[i] = f;

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, f);
    lv_anim_set_exec_cb(&a, saver_set_y);
    lv_anim_set_values(&a, SCREEN_H + SY(90), -SY(140));            // rise off-bottom to off-top (loops unseen)
    lv_anim_set_duration(&a, rnd_range(7000, 12000));
    lv_anim_set_delay(&a, i * 1100);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);

    lv_anim_t b;
    lv_anim_init(&b);
    lv_anim_set_var(&b, f);
    lv_anim_set_exec_cb(&b, saver_set_x);
    lv_anim_set_values(&b, bx - SX(26), bx + SX(26));                // gentle horizontal sway
    lv_anim_set_duration(&b, rnd_range(2600, 4200));
    lv_anim_set_reverse_duration(&b, rnd_range(2600, 4200));
    lv_anim_set_repeat_count(&b, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_path_cb(&b, lv_anim_path_ease_in_out);
    lv_anim_start(&b);
  }
  lv_obj_clear_flag(s_saver_hint, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(s_saver_hint);                      // prompt on top of everything
  {
    lv_anim_t hp;
    lv_anim_init(&hp);
    lv_anim_set_var(&hp, s_saver_hint);
    lv_anim_set_exec_cb(&hp, anim_opa_cb);
    lv_anim_set_values(&hp, 150, 255);  // floor kept high so the prompt stays readable
    lv_anim_set_duration(&hp, 950);
    lv_anim_set_reverse_duration(&hp, 950);
    lv_anim_set_repeat_count(&hp, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&hp);
  }
}

static void saver_hide(void) {
  if (!s_saver_on) return;
  s_saver_on = false;
  for (int i = 0; i < SAVER_N; i++) {
    if (s_saver_fruit[i]) {
      lv_anim_delete(s_saver_fruit[i], NULL);                // stop its float/sway anims first
      lv_obj_delete(s_saver_fruit[i]);
      s_saver_fruit[i] = NULL;
    }
  }
  lv_anim_delete(s_saver_hint, NULL);   // the pulse goes with the screen it is on
  lv_obj_add_flag(s_saver, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(s_saver_hint, LV_OBJ_FLAG_HIDDEN);
  // restore the panel for whatever state we returned to
  if (s_state == ST_MENU) { lv_obj_clear_flag(s_menu_panel, LV_OBJ_FLAG_HIDDEN); menu_intro(); }
  else if (s_state == ST_OVER) lv_obj_clear_flag(s_over_panel, LV_OBJ_FLAG_HIDDEN);
}

// The word recogniser moved to main/kiss_coverword.c. It went there because
// it could not be tested here: main.c links into no test binary, so "KIS"
// opened the decoy for months with every gate green. See sim/test_coverword.c.
//
// This adapter is the whole cost of the move -- the collector stores
// lv_point_t and the module takes plain int arrays, for the same reason
// kiss_gword.c does: no LVGL type crosses into code the desktop runner has
// to build.
static bool detect_cover_word(const lv_point_t *p, int n, int strokes) {
  if (n > GEST_MAX) n = GEST_MAX;
  static int kx[GEST_MAX], ky[GEST_MAX];
  for (int i = 0; i < n; i++) { kx[i] = p[i].x; ky[i] = p[i].y; }
  return cw_match(kx, ky, s_gid, n, strokes);
}

// The home tiles. The 3.5in's are a little wider than three fifths, 102 px
// eight apart, so the 18 px tile words keep their margins (assets/generators/
// kiss_mock.py draws the same boxes); the wide board's are what they were.
#define HOME_TILE_X(i) (KISS_NARROW ? 24 + (i) * 110 : SX(50) + (i) * SX(180))
#define HOME_TILE_W    (KISS_NARROW ? 102 : SX(161))
#define HOME_TILE_LW   (KISS_NARROW ? 102 : SX(160))
// A press on tile i: on the 3.5in the tile plus half its gap each side, so the
// four boxes meet and none overlaps; the wide board keeps its measured boxes.
#define TILE_HIT(i, wx0, wx1) (KISS_NARROW ? (tx >= HOME_TILE_X(i) - 4 && \
                                              tx <= HOME_TILE_X(i) + HOME_TILE_W + 3) \
                                           : (tx >= SX(wx0) && tx <= SX(wx1)))

// Where a press opens the fingerprint card: the chip's left edge, on either board.
#define HOME_CHIP_HIT_X (KISS_NARROW ? 300 : SX(566))

#if KISS_NARROW
// The fingerprint chip's box on the 3.5in, where its code is set at 23 px.
#define HOME_CHIP_X 300
#define HOME_CHIP_Y 22
#define HOME_CHIP_W 140
#define HOME_CHIP_H 36
#endif

// The tile words take the 3.5in's 18 px rung when the word fits its tile,
// and the 14 px floor only when a translation does not: at 14 they read as
// fine print under a 60 px icon. The wide board's tiles are unchanged.
static const lv_font_t *tile_font(const char *t) {
#if KISS_NARROW
  lv_point_t sz;
  lv_text_get_size(&sz, t, wt_font28(), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
  return sz.x <= HOME_TILE_LW - 14 ? wt_font28() : wt_font23();
#else
  (void)t;
  return wt_font23();
#endif
}

// center the code + caption on the baked chip frame (566..760 x 39..86 in kiss_mock.py)
static void fp_chip_place(void) {
#if KISS_NARROW
  const int cx = HOME_CHIP_X + HOME_CHIP_W / 2;
  lv_obj_update_layout(s_fp_chip);
  lv_obj_set_pos(s_fp_chip, cx - lv_obj_get_width(s_fp_chip) / 2,
                 HOME_CHIP_Y + (HOME_CHIP_H - lv_obj_get_height(s_fp_chip)) / 2);
  lv_obj_update_layout(s_fp_cap);
  lv_obj_set_pos(s_fp_cap, cx - lv_obj_get_width(s_fp_cap) / 2,
                 HOME_CHIP_Y + HOME_CHIP_H + 3);
#else
  lv_obj_update_layout(s_fp_chip);
  // Centred in the baked frame by its own height, as the 3.5in's arm does.
  // The top was a fixed SY(46), which is the centre for the 4.3in's face in
  // the 4.3in's frame; the frame scales with the canvas and the face steps by
  // rungs, so the 5in's code sat 5 px high in it, reported from the glass.
  // The 4.3in lands on 46 as before and the 7in moves down one pixel.
  lv_obj_set_pos(s_fp_chip, SX(663) - lv_obj_get_width(s_fp_chip) / 2,
                 SY(39) + (SY(86) - SY(39) - lv_obj_get_height(s_fp_chip)) / 2);
  lv_obj_update_layout(s_fp_cap);
  lv_obj_set_pos(s_fp_cap, SX(663) - lv_obj_get_width(s_fp_cap) / 2, SY(92));
#endif
}

// unlock hand-off, in two acts on the freshly-revealed home screen:
//   1) DECRYPT: the code appears center-screen as random hex noise and locks in
//      character by character, left to right, with an electric blue flicker.
//   2) GLIDE: the locked code flies into the top-right chip and crossfades into it.
// No transform_scale anywhere (a scaled label forces a draw layer the LVGL pool
// can't hold -> lv_draw_dispatch retries the alloc forever = hard hang); the
// "shrink" is faked by crossfading the mont_48 flier into the mont_28 chip.
static void fly_x_cb(void *v, int32_t x) { lv_obj_set_x((lv_obj_t *)v, x); }
static void fly_y_cb(void *v, int32_t y) { lv_obj_set_y((lv_obj_t *)v, y); }
static void fly_del_cb(lv_anim_t *a) {
  (void)a;
  if (s_fp_fly) { lv_obj_delete_async(s_fp_fly); s_fp_fly = NULL; }
}
static void fp_fly_glide(void) {
  int fw = lv_obj_get_width(s_fp_fly), fh = lv_obj_get_height(s_fp_fly);
  int sx = lv_obj_get_x(s_fp_fly), sy = lv_obj_get_y(s_fp_fly);
  lv_anim_t a;
  lv_anim_init(&a);
  lv_anim_set_var(&a, s_fp_fly);
  // The whole hand-off at half length on the 3.5in (WT_MOTION_MS): the beat to
  // read the code, the glide and both crossfades keep their order and overlap.
  lv_anim_set_duration(&a, WT_MOTION_MS(560));
  lv_anim_set_delay(&a, WT_MOTION_MS(140));   // a beat to read the locked code
  lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
  lv_anim_set_exec_cb(&a, fly_x_cb);
#if KISS_NARROW
  // Landed already: the flier started on the chip label (fp_fly_start).
  (void)fw; (void)fh;
  lv_obj_update_layout(s_fp_chip);
  lv_anim_set_values(&a, sx, lv_obj_get_x(s_fp_chip));
  lv_anim_start(&a);
  lv_anim_set_exec_cb(&a, fly_y_cb);
  lv_anim_set_values(&a, sy, lv_obj_get_y(s_fp_chip));
#else
  lv_anim_set_values(&a, sx, SX(663) - fw / 2);   // land centered on the chip frame (663,61)
  lv_anim_start(&a);
  lv_anim_set_exec_cb(&a, fly_y_cb);
  lv_anim_set_values(&a, sy, SY(61) - fh / 2);
#endif
  lv_anim_start(&a);
  // last stretch: flier fades out...
  lv_anim_set_exec_cb(&a, anim_opa_cb);
  lv_anim_set_values(&a, 255, 0);
  lv_anim_set_duration(&a, WT_MOTION_MS(200));
  lv_anim_set_delay(&a, WT_MOTION_MS(140 + 400));
  lv_anim_set_path_cb(&a, lv_anim_path_linear);
  lv_anim_set_ready_cb(&a, fly_del_cb);
  lv_anim_start(&a);
  // ...while the chip + caption fade in underneath it (then hold still: an
  // opacity pulse on the chip read as a shake on the real panel — reverted)
  lv_anim_set_ready_cb(&a, NULL);
  lv_anim_set_var(&a, s_fp_chip);
  lv_anim_set_values(&a, 0, 255);
  lv_anim_set_duration(&a, WT_MOTION_MS(240));
  lv_anim_set_delay(&a, WT_MOTION_MS(140 + 380));
  lv_anim_start(&a);
  lv_anim_set_var(&a, s_fp_cap);
  lv_anim_start(&a);
}
static lv_timer_t *s_fp_scr_tmr;
static int s_fp_scr_step;
static void fp_scramble_cb(lv_timer_t *t) {
  (void)t;
  if (!s_fp_fly) {                            // flier died under us: stop scrambling
    lv_timer_delete(s_fp_scr_tmr);
    s_fp_scr_tmr = NULL;
    return;
  }
  static const char HEXD[] = "0123456789ABCDEF";
  // Held at pure noise while the keys are still being derived. The animation
  // was always a decrypt that had nothing to decrypt -- the fingerprint was
  // known before it started. Now it is honest, and it is what pays for opening
  // the home before the session exists.
  int resolved = s_open_pending ? 0 : s_fp_scr_step - 4;
  if (s_open_pending) s_fp_scr_step = 4;      // ...and does not run out of steps
  if (resolved < 0) resolved = 0;
  if (resolved > 8) resolved = 8;
  char buf[9];
  for (int i = 0; i < 8; i++) buf[i] = (i < resolved) ? s_fp_hex[i] : HEXD[rnd(16)];
  buf[8] = 0;
  lv_label_set_text(s_fp_fly, buf);
  lv_obj_set_style_text_color(s_fp_fly,       // electric flicker while unresolved
      (s_fp_scr_step & 1) ? wt_accent() : WT_INK, 0);
  s_fp_scr_step++;
  if (resolved >= 8) {                        // locked: settle to ink and glide away
    lv_timer_delete(s_fp_scr_tmr);
    s_fp_scr_tmr = NULL;
    lv_obj_set_style_text_color(s_fp_fly, wt_accent(), 0);
    fp_fly_glide();
  }
}
static void fp_fly_start(void) {
  // A second unlock inside the ~1.25s flight would overwrite the pointer and
  // strand the first flier on the glass forever. Nothing deleted it before.
  if (s_fp_fly) { lv_obj_delete(s_fp_fly); s_fp_fly = NULL; }
  if (s_fp_scr_tmr) { lv_timer_delete(s_fp_scr_tmr); s_fp_scr_tmr = NULL; }
  // The home screen, NOT lv_layer_top(). The top layer draws above every
  // screen there is, so a flight still in the air when anything opened over
  // the home -- a tile, the fingerprint card, the setup wizard, the lock --
  // kept painting the fingerprint of those keys across it. The walk caught it
  // as an 800px "12A4BB6B" lying over NEW SEED WORDS, one screen after a wipe
  // that had just erased the wallet it names; kiss_lock is the worse one,
  // because it calls kiss_ui_forget_fp to stop remembering WHICH keys those
  // were and the flier went on drawing them over the game.
  //
  // As a child of s_home it is covered by whatever covers the home and hidden
  // with it, by construction -- no call site to add, and none for a future
  // screen to forget. Everything else on this screen (the chip, the tile
  // titles, the motes) is already a child of it, and it is created last so it
  // still draws over them.
  s_fp_fly = lv_label_create(s_home);
  lv_label_set_text(s_fp_fly, s_fp_hex);      // real code first: size the label off it
  lv_obj_set_style_text_color(s_fp_fly, wt_accent(), 0);
#if KISS_NARROW
  // The code decrypts inside its own chip, in the chip's face and spacing, so
  // the glide below has nowhere to go and the crossfade lands on the same
  // pixels. Mid screen, where the wide board starts it, is the top edge of the
  // 3.5in's tile row: the tile rims struck through the code for the whole
  // decrypt, and there is no clear band between the tagline and the tiles
  // that a code this size would fit in.
  lv_obj_set_style_text_font(s_fp_fly, &font_kiss_mono23, 0);
  lv_obj_set_style_text_letter_space(s_fp_fly, 2, 0);
  lv_obj_update_layout(s_fp_fly);
  lv_obj_update_layout(s_fp_chip);
  lv_obj_set_pos(s_fp_fly, lv_obj_get_x(s_fp_chip), lv_obj_get_y(s_fp_chip));
#else
  lv_obj_set_style_text_font(s_fp_fly, wt_font_num48(), 0);
  lv_obj_set_style_text_letter_space(s_fp_fly, 4, 0);
  lv_obj_update_layout(s_fp_fly);
  // start where the reveal card showed the code (box center 400,163 in kiss_ui.c)
  lv_obj_set_pos(s_fp_fly, SX(400) - lv_obj_get_width(s_fp_fly) / 2,
                 SY(163) - lv_obj_get_height(s_fp_fly) / 2);
#endif
  lv_obj_set_style_opa(s_fp_chip, 0, 0);      // chip appears only when the glide lands
  lv_obj_set_style_opa(s_fp_cap, 0, 0);
  lv_obj_clear_flag(s_fp_chip, LV_OBJ_FLAG_HIDDEN);
  lv_obj_clear_flag(s_fp_cap, LV_OBJ_FLAG_HIDDEN);
  s_fp_scr_step = 0;
  if (s_fp_scr_tmr) lv_timer_delete(s_fp_scr_tmr);
  // ~540ms decrypt, then glide; ~360ms on the 3.5in, whose twelve steps still
  // each get a frame of their own at 30ms.
  s_fp_scr_tmr = lv_timer_create(fp_scramble_cb, KISS_NARROW ? 30 : 45, NULL);
}

static void kiss_start(void);
static void setup_done_login(void) {       // wizard stored the seed: first login
  // Which passphrase flow depends on whose passphrase it is.
  //
  // NEW words: the passphrase is being invented, nobody has ever seen it, and a
  // typo is unrecoverable -- so it is typed twice.
  //
  // RESTORED words: the owner is re-entering one they already have, and typing
  // it twice checks nothing. The same slip made twice matches itself and opens
  // a different, valid, empty set of keys. The fingerprint screen that follows
  // the only step that can tell those apart, so it carries the check alone.
  if (kiss_setup_restoring())
    kiss_login_open_restore(kiss_start);
  else
    kiss_login_open_setup(kiss_start);
}

// A seed already owned by the user is ready, either loaded into an AMNESIC
// session or verified on the configured SD card. This is an ordinary unlock,
// not the type-twice ritual used for newly created or restored keys.
static void stored_seed_ready(void) {
  kiss_login_open(kiss_start);
}

// The wizard on demand, not just at first boot: SETTINGS reaches it straight
// after a wipe, so an owner who erased in order to type their paper back in
// is not sent round by the menu. Completing it overwrites the stored seed;
// cancelling leaves it untouched.
void kiss_begin_setup(void) {
  kiss_setup_open(lv_screen_active(), setup_done_login);
}

// Sync the home TESTNET badge to the current network. Called on unlock and by
// Settings when it closes, so flipping the network updates the home immediately.
static void kiss_home_restyle(void) {
  if (!s_home) return;
  // THE WALK FIRST, then the exceptions. Everything under the home wearing
  // WT_FLAG_ACCENT is repainted by its flag, which is the mechanism the rest
  // of the device uses and the one accent_walk's own comment argues for:
  // "keeping a static list of them in every screen that has some is how they
  // get missed".
  //
  // The home was the last screen still keeping that list, and it had already
  // missed one. The TESTNET badge is built with the flag and was not in the
  // list, so changing the theme from Settings left the word on the home
  // screen in the PREVIOUS accent -- reported from the bench as picking
  // orange and finding TESTNET still pink. Nothing about the badge was
  // wrong; nothing was calling it.
  wt_accent_restyle(s_home);
  lv_color_t ac = wt_accent();
  if (s_fp_chip) lv_obj_set_style_text_color(s_fp_chip, ac, 0);
  kiss_build_id_restyle(s_home_build_id);
  if (s_fp_fly)  lv_obj_set_style_text_color(s_fp_fly, ac, 0);
  if (s_cam_lbl) {
    const char *msg = lv_label_get_text(s_cam_lbl);
    lv_obj_set_style_text_color(s_cam_lbl, (msg && *msg) ? ac : WT_MUT, 0);
  }
  // labels keep their fixed white/grey (the CARD wears the theme, not the
  // text); re-set the TEXT though: a language switch lands here via
  // kiss_home_refresh(), and the home is built once per boot
  for (int i = 0; i < 4; i++)
    if (s_tile_ttl[i]) {
      // These objects survive a Settings language change. Refresh the font as
      // well as the text so regional CJK glyph forms switch immediately.
      lv_obj_set_style_text_font(s_tile_ttl[i], tile_font(tr(TILE_TTL_STR[i])), 0);
      lv_label_set_text(s_tile_ttl[i], tr(TILE_TTL_STR[i]));
    }
  if (s_theme_cap) {
    lv_obj_set_style_text_font(s_theme_cap, home_small_font(), 0);
    lv_label_set_text(s_theme_cap, tr(STR_H_THEME));
  }
  if (s_fp_cap) {
    lv_obj_set_style_text_font(s_fp_cap, home_small_font(), 0);
    lv_label_set_text(s_fp_cap, tr(STR_H_FINGERPRINT));
    fp_chip_place();
  }
  for (int i = 0; i < 4; i++) {
    if (s_card_frame[i]) {
      // All four, one weight. The two-tier version painted KEYS and SETTINGS
      // in WT_EDGE and left their glow uncoloured, which is what made two of the
      // four tiles look unfinished rather than secondary.
      lv_obj_set_style_border_color(s_card_frame[i], ac, 0);
      lv_obj_set_style_bg_color(s_card_frame[i], ac, 0);
      lv_obj_set_style_shadow_color(s_card_frame[i], ac, 0);
    }
    if (s_corner[i]) lv_obj_set_style_border_color(s_corner[i], ac, 0);
  }
  if (s_underline)  lv_obj_set_style_bg_color(s_underline, ac, 0);
  if (s_chip_frame) lv_obj_set_style_border_color(s_chip_frame, ac, 0);
#if KISS_PMIC
  if (s_batt_badge && !s_batt_low) lv_obj_set_style_text_color(s_batt_badge, ac, 0);
#endif
  if (s_theme_dot)  lv_obj_set_style_bg_color(s_theme_dot, ac, 0);
  if (s_theme_loop) lv_obj_set_style_text_color(s_theme_loop, ac, 0);
  if (s_theme_lbl) {
    lv_label_set_text(s_theme_lbl, wt_accent_name());
    lv_obj_set_style_text_color(s_theme_lbl, lv_color_hex(0xE8EEF7), 0);
    lv_obj_update_layout(s_theme_lbl);           // right-align: long names must not
    // The row's right edge, and the dot, the name, the loop mark and the
    // caption hang off it. It ends short of the corner bracket's box
    // (744..776, its lines on the far sides): the small board ten pixels
    // short ("MONO too close to the bottom bracket", from the bench), the
    // wide boards eight.
    const int row_r = KISS_NARROW ? SX(744) - 10 : SX(736);
    const int lh = lv_obj_get_height(s_theme_lbl);
    int lw = 0;                                  // the loop mark and its gap
    if (s_theme_loop) {
      lv_obj_update_layout(s_theme_loop);
      lw = lv_obj_get_width(s_theme_loop);
      lv_obj_set_pos(s_theme_loop, row_r - lw,
                     SY(428) + (lh - lv_obj_get_height(s_theme_loop)) / 2);
      lw += SX(10);
    }
    const int tx = row_r - lw - lv_obj_get_width(s_theme_lbl);
    const int dx = tx - SX(26);                  // the dot, and its gap to the name
    lv_obj_set_pos(s_theme_lbl, tx, SY(428));
    if (s_theme_dot) lv_obj_set_pos(s_theme_dot, dx, SY(428) + (lh - SX(16)) / 2);
    int top = SY(428);
    int left = dx;                               // the caption can run wider than the row
    if (s_theme_cap) {
      lv_obj_update_layout(s_theme_cap);
      top = SY(428) - SY(4) - lv_obj_get_height(s_theme_cap);   // the caption rides the row
      const int cx = row_r - lv_obj_get_width(s_theme_cap);
      lv_obj_set_pos(s_theme_cap, cx, top);
      if (cx < left) left = cx;
    }
    // What counts as a press on it: the row and its caption with a finger's
    // margin, and everything from there out to the corner. Nothing else on
    // this page lives below the tiles on the right.
    s_theme_hx0 = left - SX(26);
    s_theme_hy0 = top - SY(8);
  }
  for (int i = 0; i < N_MOTES; i++)
    if (s_mote[i]) lv_obj_set_style_bg_color(s_mote[i], ac, 0);
}

// The SD-storage badge: shown only when these keys live on the card, accent
// while the card is in (game_tick breathes it), an amber cross while it is
// out. Marks, not words: the pair needs no locale and the colour carries the
// state. Driven both here (immediate, on unlock and return from Settings) and
// by the game_tick hot-plug poll (catches a card pulled or pushed while idle).
static void sd_badge_sync(bool present) {
  if (!s_sd_badge) return;
  s_sd_badge_live = false;
  if (kiss_seed_mode() == WSEED_MODE_SD) {
    lv_obj_clear_flag(s_sd_badge, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(s_sd_badge,
                      present ? LV_SYMBOL_SD_CARD "  " LV_SYMBOL_OK
                              : LV_SYMBOL_SD_CARD "  " LV_SYMBOL_CLOSE);
    lv_obj_set_style_text_color(s_sd_badge, present ? wt_accent() : WT_WARN, 0);
    if (present) s_sd_badge_live = true;             // breathe in game_tick
    else         lv_obj_set_style_opa(s_sd_badge, LV_OPA_COVER, 0);  // warning stays solid
  } else {
    lv_obj_add_flag(s_sd_badge, LV_OBJ_FLAG_HIDDEN);
  }
}

#if KISS_PMIC
// The battery, beside the SD badge on the build line: a mark for how full it
// is, the percent, and the USB mark while the cable is in. Hidden until the
// board says a cell is fitted, which is how the board ships, so a board on
// USB alone shows nothing new. The 4.3in and 5in read only the cell's
// voltage, so they never show the USB mark. Amber at 15% and below while nothing is
// charging it; a signature or an update that dies half way costs a restart,
// not keys, so it warns and does not stop anything.
//
// The USB mark, not a bolt: a bolt on this device reads as Lightning, which is
// why fees wear scissors here.
static void batt_badge_sync(void) {
  if (!s_batt_badge) return;
  kiss_batt_t b;
  if (!kiss_board_batt_read(&b) || !b.present) {
    lv_obj_add_flag(s_batt_badge, LV_OBJ_FLAG_HIDDEN);
    return;
  }
  const char *mark = b.pct >= 80 ? LV_SYMBOL_BATTERY_FULL
                   : b.pct >= 55 ? LV_SYMBOL_BATTERY_3
                   : b.pct >= 30 ? LV_SYMBOL_BATTERY_2
                   : b.pct >= 10 ? LV_SYMBOL_BATTERY_1
                                 : LV_SYMBOL_BATTERY_EMPTY;
  char txt[40];
  snprintf(txt, sizeof txt, "%s %u%%%s", mark, (unsigned)b.pct,
           b.usb ? "  " LV_SYMBOL_USB : "");
  lv_label_set_text(s_batt_badge, txt);
  s_batt_low = b.pct <= 15 && !b.usb;
  lv_obj_set_style_text_color(s_batt_badge, s_batt_low ? WT_WARN : wt_accent(), 0);
  // After the SD badge when it shows, where the SD badge would be when not,
  // measured each time: the SD badge's own marks change with the card.
  int x = s_batt_x0;
  if (s_sd_badge && !lv_obj_has_flag(s_sd_badge, LV_OBJ_FLAG_HIDDEN)) {
    lv_obj_update_layout(s_sd_badge);
    x = lv_obj_get_x(s_sd_badge) + lv_obj_get_width(s_sd_badge) + SX(28);
  }
  lv_obj_set_pos(s_batt_badge, x, SY(420));
  lv_obj_clear_flag(s_batt_badge, LV_OBJ_FLAG_HIDDEN);
}
#endif

static void home_fp_publish(void);
void kiss_home_refresh(void) {
  kiss_home_restyle();
  // The chip names the keys open NOW. A new passphrase from Settings opens
  // different keys without passing through kiss_start, so the home kept the
  // old fingerprint until the next lock. Only while the chip is showing: a
  // hidden one is mid flight, and the flight lands on the fresh text anyway.
  if (s_home_on && s_fp_chip && !lv_obj_has_flag(s_fp_chip, LV_OBJ_FLAG_HIDDEN))
    home_fp_publish();
  sd_badge_sync(platform_sd_probe() != 0);
#if KISS_PMIC
  batt_badge_sync();
#endif
  if (!s_net_lbl) return;
  if (kiss_testnet()) {
    lv_label_set_text(s_net_lbl, kiss_net_name());   // TESTNET or SIGNET
    lv_obj_clear_flag(s_net_lbl, LV_OBJ_FLAG_HIDDEN);
    // CENTRED AS A PAIR, measured after the word is set: SIGNET and TESTNET are
    // different widths and so is every locale, so the dot's x comes off the
    // rendered label rather than a number written here.
    lv_obj_update_layout(s_net_lbl);
    const int lw = lv_obj_get_width(s_net_lbl), gap = 10;
    const int x0 = (SCREEN_W - (8 + gap + lw)) / 2;
    if (s_net_dot) {
      lv_obj_set_pos(s_net_dot, x0, SY(56));
      lv_obj_clear_flag(s_net_dot, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_set_pos(s_net_lbl, x0 + SX(8) + gap, SY(52));
  } else {
    lv_obj_add_flag(s_net_lbl, LV_OBJ_FLAG_HIDDEN);
    if (s_net_dot) lv_obj_add_flag(s_net_dot, LV_OBJ_FLAG_HIDDEN);
  }
}

#ifdef SIMULATOR
// sim-only: drive the bottom-center status slot so the SD-insert indicator can
// be previewed (the real poll is device-only — no SDMMC in the sim).
void sim_home_status(const char *msg) {
  if (!s_cam_lbl) return;
  lv_label_set_text(s_cam_lbl, msg);
  lv_obj_set_style_text_color(s_cam_lbl, wt_accent(), 0);
}
#endif

// Ambient life while the home idles: dim ink dots rising slowly through the
// grid. HARD RULE (found the hard way): every animated position, including
// travel endpoints and parking spots, must stay INSIDE the parent's bounds.
// A child moving outside the parent makes LVGL invalidate the WHOLE parent
// every tick -> the entire baked home re-renders + re-blits = panel-wide
// twitching. In-bounds, only the dots' tiny dirty rects redraw (sim-proven:
// 24,774 changed px/frame out-of-bounds vs 133 in-bounds).
// the tile labels settle in: a short staggered drop + fade, left to right,
// then they hold still (translate/opa only). Runs on every unlock.
static void tiles_settle(void) {
  for (int i = 0; i < 4; i++) {
    // One readable title per card. The old 14px subtitles repeated what the
    // icon/title already said, so removing them also lets the title sit at the
    // visual centre of the label area.
    lv_obj_t *label = s_tile_ttl[i];
    const int base = SY(TILE_LBL_Y + 22);
    if (!label) return;
    lv_anim_delete(label, NULL);        // re-unlock mid-settle: start clean
    lv_obj_set_style_opa(label, 0, 0);
    lv_obj_set_y(label, base - SY(12));
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, label);
    lv_anim_set_delay(&a, WT_MOTION_MS(120 + i * 70));   // half on the 3.5in
    lv_anim_set_duration(&a, WT_MOTION_MS(260));
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, fly_y_cb);
    lv_anim_set_values(&a, base - SY(12), base);
    lv_anim_start(&a);
    lv_anim_set_exec_cb(&a, anim_opa_cb);
    lv_anim_set_values(&a, 0, 255);
    lv_anim_start(&a);
  }
}

static void motes_start(void) {
  static const int mx[N_MOTES]  = {SX(150), SX(260), SX(430), SX(590), SX(735)};
  static const int mms[N_MOTES] = {9000, 12400, 7600, 10800, 14200};
  for (int i = 0; i < N_MOTES; i++) {
    if (!s_mote[i]) return;
    lv_anim_delete(s_mote[i], NULL);
    lv_obj_set_pos(s_mote[i], mx[i], SY(474));
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_mote[i]);
    lv_anim_set_exec_cb(&a, fly_y_cb);
    lv_anim_set_values(&a, SY(474), 2);
    lv_anim_set_duration(&a, mms[i]);
    lv_anim_set_delay(&a, i * 900);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_repeat_delay(&a, 500 + i * 400);
    lv_anim_start(&a);
    lv_anim_set_exec_cb(&a, anim_opa_cb);   // independent shimmer on top
    lv_anim_set_values(&a, SY(30), SY(120));
    lv_anim_set_duration(&a, 2600 + i * 500);
    lv_anim_set_reverse_duration(&a, 2600 + i * 500);
    lv_anim_set_delay(&a, 0);
    lv_anim_set_repeat_delay(&a, 0);
    lv_anim_start(&a);
  }
}

static void motes_stop(void) {
  for (int i = 0; i < N_MOTES; i++) {
    if (!s_mote[i]) return;
    lv_anim_delete(s_mote[i], NULL);
    lv_obj_set_style_opa(s_mote[i], 0, 0);
    lv_obj_set_y(s_mote[i], SY(474));           // parked in-bounds (invisible: opa 0)
  }
}

// The four bytes the chip carries, read from wherever the last unlock left
// them. Split out because the provisional open calls it twice: once with
// nothing to say, and again when the derivation lands.
static void home_fp_publish(void) {
  uint8_t fp[4];
  kiss_ui_last_fp(fp);
  snprintf(s_fp_hex, sizeof(s_fp_hex), "%02X%02X%02X%02X", fp[0], fp[1], fp[2], fp[3]);
  if (!s_fp_chip) return;
  lv_label_set_text(s_fp_chip, s_fp_hex);
  fp_chip_place();
}

static void kiss_start(void) {           // unlocked via login -> reveal the home
  // A login that lands while the home is still up (restoring words with a
  // passphrase is one) has just opened different keys, so the chip must be
  // repainted before the early return or it keeps naming the old ones.
  if (s_home_on) { home_fp_publish(); return; }
  // The LVGL pointer indev is created lazily, and until this release the ONLY
  // things that created it were the login screen and the setup wizard -- every
  // way into the signer went through one of them. The decoy does not: it opens
  // the session and lands here directly, so it arrived with no indev at all.
  //
  // The game never noticed, because game_tick reads the touch controller itself
  // (read_touch) and does not go through LVGL. But every SUB-screen behind it is
  // ordinary LVGL buttons, so Settings, Receive, Sign and the scan screen's
  // CLOSE all drew perfectly and ignored every touch -- a screen that looks
  // alive and is deaf, with the UI task still running and nothing in the log.
  //
  // It belongs here rather than in kiss_open_decoy: this is the one point
  // every way in passes through, so no future entry path can miss it again.
  kiss_ui_ensure_indev();
  kiss_ykwatch_game(false);              // the YubiKey watch is for the cover only
  s_home_on = true;
  {  // the home chip shows the fingerprint of the keys that were just unlocked
    home_fp_publish();          // ...or of nothing yet, if they are still landing
    if (s_fp_chip) {
      lv_obj_add_flag(s_fp_chip, LV_OBJ_FLAG_HIDDEN);  // revealed when the flight lands
      lv_obj_add_flag(s_fp_cap, LV_OBJ_FLAG_HIDDEN);
      kiss_home_restyle();
      fp_fly_start();
    }
  }
  saver_hide();
  menu_idle_drift_stop();          // nothing under the home may keep moving
  lv_obj_add_flag(s_menu_panel, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(s_over_panel, LV_OBJ_FLAG_HIDDEN);
  lv_obj_clear_flag(s_home, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(s_home);
  tiles_settle();                          // labels drop in, staggered
  motes_start();                           // ambient idle drift
  kiss_home_refresh();                   // show/hide the TESTNET badge for this session
  s_home_act_t = lv_tick_get();          // fresh idle clock for this session
}

static void kiss_lock(void) {            // back to the game cover (tap the KISS logo)
  if (!s_home_on) return;
#ifndef SIMULATOR
  if (camera_spike_is_on()) {              // never leave the camera running behind the game
    camera_spike_toggle(s_home, kiss_board_i2c_bus());
    if (s_cam_lbl) lv_label_set_text(s_cam_lbl, camera_spike_status());
  }
#endif
  s_home_on = false;
  s_home_swallow = false;
  s_real_pending = false;
  if (s_fp_card) { lv_obj_delete(s_fp_card); s_fp_card = NULL; }
  // Everything this session opened goes with it: a borrowed keyboard, ADD A
  // PASSPHRASE, the backup check from Settings, the ways in wizards. Each
  // holds a callback back into Settings, and left standing over the locked
  // signer that callback was a way to the seed words with nobody logged in.
  //
  // Here and not as closes in SCREENS: every way to lock ends in this
  // function, and those rows cannot own a close, because the same screens
  // run in setup and restore, where the deadline must wipe the entry and
  // take nothing else. Each close below asks who opened its screen and
  // leaves a setup's alone.
  kiss_ui_session_close();
  kiss_setup_lock_close();
  kiss_duress_ui_lock_close();
  kiss_yubikey_ui_lock_close();
  kiss_word_ui_lock_close();
  kiss_ykwatch_forget_proof();           // a YubiKey change needs proof again
  bool card = kiss_session_card();
  kiss_session_close();                  // locked: no key material stays in RAM
  if (card) kiss_cardtask_cancel();      // and the card is powered down
  kiss_ui_forget_fp();                   // and no memory of WHICH keys they were
  motes_stop();
  lv_obj_add_flag(s_home, LV_OBJ_FLAG_HIDDEN);
  s_state = ST_MENU;
  lv_obj_clear_flag(s_menu_panel, LV_OBJ_FLAG_HIDDEN);
  s_gest_swallow = true;                   // ignore the rest of this tap so we land on the menu
  cw_quick_reset();                        // a tap from the last session pairs with nothing
  kiss_ykwatch_game(true);                 // back on the cover: watch for the YubiKey
  menu_intro();
}

// kiss_settings.c: seed already wiped + session closed; just drop to the game.
void kiss_wiped_lock(void) { kiss_lock(); }

// The decoy signer opens STRAIGHT from the game: empty BIP39 passphrase, no
// keyboard, nothing on screen suggesting there is another way in. It is a real
// signer -- own fingerprint, pairs, signs -- which is the point: the story an
// attacker is shown has to survive them using it.
// The gesture just opened a screen, and the finger that drew it is still down.
//
// LVGL resolves the pressed object during the press and delivers the click on
// the release, so a screen that appears mid-stroke inherits that touch: the last
// letter of KISS ends inside whatever now sits under the fingertip, and the lift
// clicks it. On a wiped device that meant the gesture picked CREATE or RESTORE
// by itself and the setup chooser was never seen. It was luck that kept it
// harmless before -- the 340px pills there stopped at x=388 and the stroke ends
// at 462. Rows are 716 wide and run the width of the page.
//
// The mechanism is already in this file for the decoy, which has the same
// problem for the same reason and is the only exit that ever set the flag.
// game_tick does the arming; this just says when.
static void gesture_swallow(void) {
  // Arm LVGL HERE, not only from game_tick's poll. A stroke is classified on the
  // lift, so this runs during the very release that would deliver the stray
  // click, and there is no ordering guarantee between game_tick and the input
  // device's own timer -- wait for the next tick and the click may already be
  // gone. lv_indev_wait_release clears the resolved object as well as arming the
  // flag, so a release still to be processed has nothing left to click.
  for (lv_indev_t *d = lv_indev_get_next(NULL); d; d = lv_indev_get_next(d))
    lv_indev_wait_release(d);
  s_home_swallow = true;
  s_home_swallow_t = lv_tick_get();
}

static void kiss_open_decoy(void) {
  // Still deriving. Open anyway: the home does not need the keys to be drawn,
  // only to be USED, and the fingerprint chip spends its first moments as a
  // scramble that now genuinely has nothing to resolve to yet. session_land
  // finishes the job when the other core is done, and the home refuses every
  // touch until it has. Without this the door waited on a 530ms derivation and
  // the window's length stopped mattering at all.
  if (s_prep == PREP_RUN) {
    s_open_pending = true;
    gesture_swallow();
    kiss_start();
    return;
  }
  // Already derived, or never started. This is a memcpy and a re-blind; the
  // inline derive is for the ways in that have no window at all -- the two tap
  // shortcut, and a device whose prepare task would not start.
  int rc;
  if (s_prep == PREP_DONE) {
    rc = s_prep_rc ? s_prep_rc : kiss_session_activate_prepared();
    s_prep = PREP_IDLE;
    s_prep_drop = false;
  } else {
    rc = kiss_session_open(NULL);
  }
  if (rc != 0) {                        // no seed, or derivation failed
    kiss_login_open(kiss_start);      // fall back to the ordinary way in
    return;
  }
  // Set it either way. A failed derivation used to leave whatever the last
  // session put here, which on a decoy is the real keys' fingerprint. The
  // open above is what can fail; by here there is a session, and asking IT
  // costs a hash instead of a second PBKDF2 over the whole seed.
  uint8_t fp[4] = {0};
  (void)kiss_session_fingerprint(fp);
  kiss_ui_set_last_fp(fp);
  gesture_swallow();                      // the finger may still be mid-word
  kiss_start();
}

// The other core finished while the home was already on the glass. Publish the
// session, let the scramble resolve to something true, and hand the tiles back.
static void session_land(void) {
  s_open_pending = false;
  int rc = s_prep_rc ? s_prep_rc : kiss_session_activate_prepared();
  s_prep = PREP_IDLE;
  s_prep_drop = false;
  if (rc != 0) {
    // The seed went bad between open_door's check and here -- corrupt storage,
    // not a missing one. Take the home back down rather than leave a signer on
    // screen with no keys behind it, and ask the ordinary way in.
    //
    // By hand rather than kiss_lock, which closes a SESSION and there is none to
    // close: its kiss_session_close reaches kiss_seed_forget, and on an AMNESIC
    // device that clears the only copy of the seed there is. The teardown for a
    // derivation that failed would have destroyed the words a retry needs.
    s_home_on = false;
    s_home_swallow = false;
    kiss_ui_forget_fp();              // do not go on naming keys nothing opened
    motes_stop();
    lv_obj_add_flag(s_home, LV_OBJ_FLAG_HIDDEN);
    s_state = ST_MENU;
    lv_obj_clear_flag(s_menu_panel, LV_OBJ_FLAG_HIDDEN);
    kiss_login_open(kiss_start);      // the same hand-off stored_seed_ready makes
    return;
  }
  uint8_t fp[4] = {0};
  (void)kiss_session_fingerprint(fp);
  kiss_ui_set_last_fp(fp);
  home_fp_publish();
}

// A Satochip card's keys are read (kiss_setup.c's card screen saw the worker
// reach CT_READY): open the session on them and the home, the way the decoy
// opens -- no login keyboard, because the card already took its PIN.
static void cover_pending_clear(void);   // with the door logic below
static void card_landed(void) {
  cover_pending_clear();             // no prepared seed session may survive this
  s_real_pending = false;
  if (kiss_session_open_card() != 0) {
    kiss_cardtask_cancel();          // the card went between READY and here
    return;
  }
  uint8_t fp[4] = {0};
  (void)kiss_session_fingerprint(fp);
  kiss_ui_set_last_fp(fp);
  gesture_swallow();
  kiss_start();
}

// A SeedKeeper card's seed words are in RAM for this session only
// (kiss_seed_open_temp): ask for the passphrase the way an amnesic load does.
static void seedcard_landed(void) {
  cover_pending_clear();             // no prepared seed session may survive this
  s_real_pending = false;
  stored_seed_ready();
}

#ifdef SIMULATOR
// The simulator's way past the wizard: open a known signer.
//
// "signer" and not "wallet" -- a wallet is what a coordinator watches, and
// nothing here hands anyone a coordinator view. The identity a passphrase
// selects is a signer in this product's own words: the duress family names the
// spare signer and the real signer, and this is the same shape, opened with a
// known seed instead of a typed passphrase.
//
// Every interesting screen -- sign, receive, the keys page, settings -- sits
// behind first boot, and first boot is fifty dice rolls and a quiz. That is the
// right shape for a device somebody owns and the wrong shape for a link
// somebody was sent, who will close the tab long before they reach the part
// worth seeing.
//
// This is not a shortcut through the crypto: it stores a real mnemonic and
// opens a real session, so the fingerprint on the home screen and every address
// behind it are derived the way the device derives them. It is a shortcut past
// the COLLECTION of the words, nothing else. kiss_start is static, which is why
// this lives here rather than in the frontend -- same reason sim_capture_word
// does, and it takes the same sequence kiss_open_decoy just above uses, which
// is the one path in this file that reaches the home without a login screen.
void sim_open_signer(const char *mnemonic, const char *passphrase)
{
    if (!mnemonic) return;
    const char *pass = (passphrase && *passphrase) ? passphrase : NULL;
    kiss_seed_set_mode(WSEED_MODE_KEEP);
    if (kiss_seed_store(mnemonic) != WSEED_OK) return;
    if (kiss_session_open(pass) != 0) return;
    uint8_t fp[4] = {0};
    (void)kiss_session_fingerprint(fp);
    kiss_ui_set_last_fp(fp);
    gesture_swallow();
    kiss_start();
}
#endif

// Which signer the draw that just finished opens: 1 = the real one (ask for the
// passphrase), 0 = the decoy (open it now), -1 = not a KISS at all.
//
// The modifier has to be classified SEPARATELY from the word, because it
// changes the word's shape. An underline is wide and low, and it merges the
// letters' x-clusters into one blob -- detect_cover_word needs >=3 and would reject
// the very draw the owner meant. So the word is matched against everything
// BEFORE the final stroke, and the final stroke goes to the classifier alone.
//
// This function recognises shapes; it does not decide anything. The decision is
// kiss_duress_route, which lives in kiss_duress.c because nothing here is
// linked into a test binary.
//
// It consults kiss_duress_real() again, and the leak the audit found is closed
// at its source instead of by ignoring the setting. That leak was on the BARE
// WORD -- a configured device answered it with the decoy, an unconfigured one
// with a passphrase keyboard, so one gesture separated them. The bare word now
// answers with the decoy in every configuration, which is what leaves the
// stroke free to decide. Which stroke was drawn matters here for the first
// time, so pass the classifier's real answer and never a stand-in.
// The last answer unlock_kind gave, for the scripted walk to assert on. The
// walk cannot reliably assert on WHICH SCREEN follows -- that depends on
// storage mode, card presence and where in the walk it stands -- but the
// routing decision is the property the audit findings were about, and it is
// exactly one value.
#ifdef SIMULATOR
int g_last_unlock_kind = -2;
#endif

// Match the draw against the owner's own written word.
//
// Returns how many STROKES the word consumed, or 0 if the draw does not begin
// with it. The word's own stroke count is what says where it ends, which is the
// one measurement that survives a shaky hand: the template stores it, and
// gw_distance refuses to compare across a different one anyway.
//
// Prefix, not equality, for the same reason KISS is: whatever strokes are left
// over are the mark that picks the door.
static int written_word_match(const gw_template_t *stored)
{
    if (!stored || !stored->set || s_strokes < stored->strokes)
        return 0;
    // Points belonging to the first `stored->strokes` strokes. s_gid is 1 based
    // (the collector increments s_strokes before stamping), so the word is
    // every point whose id is <= the stored count.
    int n = 0;
    for (int i = 0; i < s_gn; i++)
        if (s_gid[i] <= stored->strokes) { s_mx[n] = s_gpt[i].x; s_my[n] = s_gpt[i].y; s_msid[n] = s_gid[i]; n++; }
    gw_template_t t;
    if (gw_make(s_mx, s_my, s_msid, n, &t) != 0)
        return 0;
    return gw_matches(stored, &t) ? stored->strokes : 0;
}

// The one mark after the owner's own word, read the way a mark after KISS is:
// against the bounding box of the word's ink, here the first `word_strokes`
// strokes. WDG_NONE when there is no mark or it is no shape the classifier
// knows.
static int word_mark(int word_strokes)
{
    int bx0 = 0, by0 = 0, bx1 = -1, by1 = -1, n = 0;
    for (int i = 0; i < s_gn; i++) {
        const int x = s_gpt[i].x, y = s_gpt[i].y;
        if (s_gid[i] <= word_strokes) {
            if (bx1 < bx0) { bx0 = bx1 = x; by0 = by1 = y; continue; }
            if (x < bx0) bx0 = x;
            if (x > bx1) bx1 = x;
            if (y < by0) by0 = y;
            if (y > by1) by1 = y;
        } else {
            s_mx[n] = x; s_my[n] = y; n++;
        }
    }
    if (bx1 < bx0 || n == 0)
        return WDG_NONE;
    return kiss_duress_classify(s_mx, s_my, n, bx0, by0, bx1, by1);
}

// A word used to be read as a run of classified free marks, one per stroke;
// free_marks lived here and did that. 1b24d57 replaced it with shape matching
// (written_word_match above), which asks whether the draw LOOKS like the one it
// was taught rather than trying to name each stroke, and nothing has called
// free_marks since. It stayed as a -Wunused-function warning on every device
// build. kiss_duress_classify_free, the classifier it used, is still the
// modifier reader and still under test in sim/test_duress.c.

#ifdef SIMULATOR
// Build a template from whatever the collector is holding, so the walk can
// teach the device a word through the same ink the game reads rather than by
// hand-filling the struct. Exists only here: nothing on the device needs it,
// and the enrolment screen has its own capture.
int sim_capture_word(gw_template_t *out)
{
    int n = 0;
    for (int i = 0; i < s_gn; i++) {
        s_mx[n] = s_gpt[i].x; s_my[n] = s_gpt[i].y; s_msid[n] = s_gid[i]; n++;
    }
    return gw_make(s_mx, s_my, s_msid, n, out);
}
#endif

static int unlock_kind(void) {
  // An owner who set their own word replaces KISS OUTRIGHT. detect_cover_word is not
  // consulted below, and that is the feature: a locked device shows Fruit
  // Island, the branding only exists past the unlock, and a device that does
  // not answer to the word has the honest cover story of not being a signer.
  //
  // Same two doors, same rule as KISS. The word alone opens the spare; the
  // word plus one more mark asks for the passphrase, and once a swipe is
  // chosen that mark has to be it. kiss_duress_route still decides, through
  // route_marked, so the bare word opens the spare whatever is configured.
  gw_template_t stored;
  if (gw_stored_get(&stored)) {
    int used = written_word_match(&stored);
    int n = used ? s_strokes : 0;
    // used == 0 covers both a miss and an unreadable stroke, and answers the
    // same way a wrong draw always has: nothing happens and nothing is said.
    // n - used > 1 is trailing junk after a correct word, which is not a way
    // in either -- a door is the word and at most one mark, never a paragraph.
    int k = WDR_NONE;
    if (used > 0 && n - used <= 1)
      k = kiss_duress_route_marked(true, n - used == 1,
                                   n - used == 1 ? word_mark(used) : WDG_NONE);
    // DECIDED: a draw that can no longer become the word is cleared HERE, on
    // the lift, not left to the 3s idle. The word is the FIRST stored.strokes
    // strokes of the buffer, so once that many have been drawn without
    // matching, no later stroke can change the answer -- and every attempt
    // after it appended to the corpse instead of starting fresh. The device
    // then answered to nothing at all until the owner put their hand down for
    // a full three seconds, which is not what a person does between two tries.
    //
    // Reported from the bench as a signer that would not open to its own
    // word. The log showed the strokes counting 1..17 across five attempts,
    // 2.5s apart, and never resetting. The heuristic that catches an abandoned
    // KISS is switched OFF whenever a word is stored -- it is built on the
    // letters being drawn left to right, which a custom word is not -- so the
    // idle was the only clear there was.
    if (k == WDR_NONE && !s_cover_pending && s_strokes >= stored.strokes) {
      s_gn = 0; s_strokes = 0;
    }
#ifdef SIMULATOR
    if (k != WDR_NONE) g_last_unlock_kind = k;
#endif
    return k;
  }
  if (s_strokes >= 5 && s_stroke_n0 >= 12 && s_gn > s_stroke_n0) {
    int bx0 = s_gpt[0].x, bx1 = bx0, by0 = s_gpt[0].y, by1 = by0;
    for (int i = 1; i < s_stroke_n0; i++) {          // bbox of the WORD only
      if (s_gpt[i].x < bx0) bx0 = s_gpt[i].x;
      if (s_gpt[i].x > bx1) bx1 = s_gpt[i].x;
      if (s_gpt[i].y < by0) by0 = s_gpt[i].y;
      if (s_gpt[i].y > by1) by1 = s_gpt[i].y;
    }
    if (detect_cover_word(s_gpt, s_stroke_n0, s_strokes - 1)) {
      int n = 0;
      for (int i = s_stroke_n0; i < s_gn; i++) {
        s_mx[n] = s_gpt[i].x; s_my[n] = s_gpt[i].y; n++;
      }
      int stroke = kiss_duress_classify(s_mx, s_my, n, bx0, by0, bx1, by1);
      if (stroke != WDG_NONE) {
        int k = kiss_duress_route(true, stroke);
#ifdef SIMULATOR
        g_last_unlock_kind = k;
#endif
        return k;
      }
      // an unrecognized final scribble is not a modifier: fall through to the
      // plain-word test below, which lands on the decoy. A scribble must never
      // be the thing that surfaces a passphrase prompt.
    }
  }
  int k = kiss_duress_route(detect_cover_word(s_gpt, s_gn, s_strokes), WDG_NONE);
#ifdef SIMULATOR
  if (k != WDR_NONE) g_last_unlock_kind = k;   // a non-word is not an answer
#endif
  return k;
}

// Where a finished way in actually lands.
//
// Every gesture that opens something comes through here, which is the whole
// reason it exists: the two tap shortcut must not reinvent the checks the draw
// already makes. No seed on here means one of two things -- an AMNESIC device
// (nothing is ever stored, so every power-on loads the seed first, then the
// normal one-passphrase login), or a fresh device that needs the whole setup
// wizard. Neither has a decoy to open, whichever gesture asked.
//
// `immediate` decides whether a decoy opens now or after the settling wait.
// COVER_OPEN_DELAY_MS exists so the bare word can still collect a modifier
// stroke, and so both doors open on the same beat and cannot be told apart by
// timing. A shortcut with one door has neither problem: nothing can follow a
// tap, and there is no second door to compare it to.
#ifndef SIMULATOR
static void prep_task(void *arg) {
  (void)arg;
  s_prep_rc = kiss_session_prepare(NULL);
  s_prep = PREP_DONE;
  vTaskDelete(NULL);
}
#endif

// Let go of a prepared session that is not going to be opened. While the task
// still runs there is nothing safe to free, so the ask is recorded and the
// sweep at the top of game_tick lands it the moment the task is done.
static void prep_drop(void) {
  if (s_prep == PREP_RUN) { s_prep_drop = true; return; }
  if (s_prep == PREP_DONE) kiss_session_discard_prepared();
  s_prep = PREP_IDLE;
  s_prep_drop = false;
}

// The word landed: start the clock, and start deriving what it opens. Nine
// places used to assign s_cover_pending by hand and every one of them would
// now have had a key to free as well, so they go through these two instead.
static void cover_pending_set(void) {
  s_cover_pending = true;
  s_cover_at = lv_tick_get();
  if (s_prep != PREP_IDLE) return;         // already deriving the same thing
  s_prep_drop = false;
  s_prep = PREP_RUN;
#ifdef SIMULATOR
  // The stub costs nothing, and that is the problem: derived instantly, the
  // provisional home never exists here, and it is the state an owner spends
  // ~440ms looking at on every single unlock. Hold it for a comparable number
  // of ticks so the walk opens it, photographs it, and the 21-locale gate has
  // an opinion about it. The device's own timing comes from a real PBKDF2.
  s_prep_rc = kiss_session_prepare(NULL);
  s_sim_prep_ticks = SIM_PREP_TICKS;
#else
  // CPU1: the main task is pinned to CPU0 (CONFIG_ESP_MAIN_TASK_AFFINITY_CPU0),
  // so this is real overlap rather than time sliced against the display. Its
  // priority is read off the caller rather than named -- the caller IS the
  // display loop, and CONFIG_ESP_MAIN_TASK_PRIORITY does not exist on IDF 6.
  if (xTaskCreatePinnedToCore(prep_task, "kissprep", 8192, NULL,
                              uxTaskPriorityGet(NULL), NULL, 1) != pdPASS)
    s_prep = PREP_IDLE;                    // no task: the open derives inline
#endif
}

static void cover_pending_clear(void) {
  s_cover_pending = false;
  prep_drop();
}

static void open_door(int kind, bool immediate) {
  int seed_mode = kiss_seed_mode();
  if (seed_mode == WSEED_MODE_SD) {
    // An SD seed with its card removed/corrupt is still a configured seed.
    // Check it BEFORE generic seed existence; never mistake removable storage
    // for a factory-fresh device and silently offer to create over it.
    int sd_rc = kiss_setup_sd_status();
    if (sd_rc != WSEED_OK) {
      kiss_setup_open_sd_missing(lv_screen_active(), sd_rc, stored_seed_ready);
      gesture_swallow();
      cover_pending_clear();
      s_gn = 0; s_strokes = 0;
      return;                        // the retry screen owns the hand-off now
    }
  }
  if (!kiss_seed_exists()) {
    if (seed_mode == WSEED_MODE_AMNESIC)
      kiss_setup_open_load(lv_screen_active(), stored_seed_ready);
    else kiss_setup_open(lv_screen_active(), setup_done_login);
    gesture_swallow();               // the finger is still on the panel
    cover_pending_clear();
    s_gn = 0; s_strokes = 0;
    return;
  }
  if (kind == WDR_REAL) {            // a modifier stroke: ask for the passphrase
    cover_pending_clear();           // the spare's keys are not the ones wanted
    s_real_pending = true;           // same beat as the decoy: see COVER_OPEN_DELAY_MS
    s_real_at = lv_tick_get();
    gesture_swallow();
    s_gn = 0; s_strokes = 0;
    return;
  }
  if (immediate) {
    cover_pending_clear();
    kiss_open_decoy();
    s_gn = 0; s_strokes = 0;
    return;
  }
  // Bare KISS on a signer that HAS a stroke configured. Do not open anything
  // yet -- the modifier may still be coming. game_tick's idle branch opens the
  // decoy once the panel has been quiet for COVER_OPEN_DELAY_MS, and the points
  // are kept meanwhile so the next stroke can still be classified against the
  // word. The derivation the open needs starts here too, on its own core, so
  // the wait is spent rather than added to.
  cover_pending_set();
}

// ---- idle auto-lock: an unlocked signer must not sit open forever ----
// 5 min, matching the cosmetic screensaver (IDLE_MS) and Sparrow's default.
// It was 2 min since the first commit, which is the timeout people actually
// hit: reading a warning screen or checking an address against a phone takes
// longer than that, and being thrown back to the game mid-read reads as a bug.
// This is the SECURITY timeout, not the screensaver -- it drops the session key.
#define KISS_AUTOLOCK_MS 300000

// An hour where the coins are not real, for the same reason the corner opens on
// two taps there: five minutes is a timeout a testing afternoon hits over and
// over, and every one of them costs a re-entry to reach keys that guard
// nothing. It is the only knob in this file that trades security for
// convenience, so it is spelled out: on MAINNET nothing here changes.
#define KISS_AUTOLOCK_TEST_MS 3600000

static uint32_t autolock_ms(void) {
  return kiss_testnet() ? KISS_AUTOLOCK_TEST_MS : KISS_AUTOLOCK_MS;
}

#ifdef SIMULATOR
// The walk runs the real clock down rather than mocking it, so it has to know
// which deadline it is waiting for -- and asserting the two differ is what
// stops a future edit quietly giving mainnet the hour.
uint32_t sim_autolock_ms(void) { return autolock_ms(); }
#endif

// The four home tiles answer a press with NOTHING drawn.
//
// This is the third and last version of that decision, so the reasoning is
// worth keeping. It began as a glass pane that sat under the finger for as
// long as the finger was down, which on a tile you hold for half a second
// reads as the screen having got stuck. That was replaced by one 190ms accent
// flash, on the theory that a press has to be acknowledged somehow. It does
// not. The acknowledgement IS the screen changing, and on a target this large
// there is no ambiguity about what you hit: a flash between the touch and the
// new screen is one more thing happening in a place the eye is already leaving.
//
// s_tile_pend stays and has nothing to do with any of this. It is the latch
// that makes a tile open on RELEASE rather than on touch, so a finger that
// lands on the wrong tile can slide off it and let go without opening it.
// Home and KEYS use the same fingerprint explainer. The delete event clears
// this input gate whether the card closes by its OK action or by tapping outside.
static void fp_card_deleted_cb(lv_event_t *e) {
  (void)e;
  s_fp_card = NULL;
}

static void fp_card_open(void) {
  if (s_fp_card) return;
  s_fp_card = kiss_info_fp_card_open(s_home, s_fp_hex, true);
  if (s_fp_card)
    lv_obj_add_event_cb(s_fp_card, fp_card_deleted_cb, LV_EVENT_DELETE, NULL);
}

// ---- the screen registry ---------------------------------------------------
//
// One row per screen that can be over the home, because keeping the same
// facts in three hand-maintained lists is what has now failed twice. The
// A dead touch panel is invisible: the screen draws perfectly and ignores
// every finger, and nothing on it says so. Worn by the game cover in the
// game's own voice -- a hardware complaint reveals nothing about what else
// this box is -- with the one instruction that always applies here: replug
// (this board never boots off a USB reset, so replug IS the restart). On an
// update's first boot the withheld mark_valid turns that same replug into
// the rollback that brings back the firmware whose touch worked.
// Returns the label so the walk can photograph it and take it back down.
// A chip, not a line of text: this sits on the game's artwork, where bare
// amber words are unreadable and unframed (kit rule 1). wt_state_chip is the
// same framed mark Settings and the words page wear for a status fact, and it
// self sizes, so 21 locales need no geometry here.
lv_obj_t *kiss_touch_dead_banner(lv_obj_t *parent)
{
  lv_obj_t *chip = wt_state_chip(parent,
                                 tr_sym(LV_SYMBOL_WARNING, STR_G_TOUCH_DEAD),
                                 WT_WARN);
  // Opaque, unlike everywhere else the chip is used: those sit on a screen
  // background, this sits on the game's artwork, and the kit's translucent
  // fill let a palm tree through the middle of the sentence.
  lv_obj_set_style_bg_color(chip, lv_color_hex(0x0B0D12), 0);
  lv_obj_set_style_bg_opa(chip, LV_OPA_COVER, 0);
  // font23, overriding the chip default. A state chip is a MARK and font14 is
  // right for one -- but this chip is the only thing on the screen when the
  // touch panel is dead, and it is the instruction that gets the owner out of
  // that state. The chip self sizes, so nothing else moves.
  lv_obj_set_style_text_font(chip, wt_font23(), 0);
#if KISS_NARROW
  // The kit's 6 px sides left the last letter 7 px from the chip's edge on
  // the 3.5in, where this sentence nearly spans the glass; 12 clears it. A
  // translation longer than the glass wraps inside 16 px margins rather than
  // running off both edges.
  lv_obj_set_style_pad_hor(chip, 12, 0);
  lv_obj_update_layout(chip);
  const bool wrapped = lv_obj_get_width(chip) > SCREEN_W - 32;
  if (wrapped) {
    lv_obj_set_width(chip, SCREEN_W - 32);
    lv_obj_set_style_text_align(chip, LV_TEXT_ALIGN_CENTER, 0);
  }
#endif
  lv_obj_update_layout(chip);
  // Bottom edge, not the top: the top is where the game's own title art is,
  // and the fault does not get to cover the cover story.
  int chip_y = SCREEN_H - lv_obj_get_height(chip) - SY(12);
#if KISS_NARROW
  // Two lines at the bottom edge reached up through the PLAY label (the
  // button's top is SY(356) in menu_mock.py), so a wrapped chip sits on the
  // island instead, 6 px above the button.
  if (wrapped) chip_y = SY(356) - 6 - lv_obj_get_height(chip);
#endif
  lv_obj_set_pos(chip, (SCREEN_W - lv_obj_get_width(chip)) / 2, chip_y);
  lv_obj_move_foreground(chip);
  return chip;
}

// firmware screen was in NEITHER the auto-lock list nor the touch owner list,
// which is how the idle lock left it lit with RECOVERY WORDS two taps away.
// kiss_word_ui was missing from the touch owner list before it, so the game's
// sampler read the same strokes the writing canvas did and opened tiles
// underneath a screen that still looked correct.
//
// Neither was hard to fix and neither was ever going to be noticed: adding a
// screen meant editing code that does not mention the screen. A row here is the
// whole registration.
//
// ORDER IS PART OF THE DATA. Scan closes first so the camera stops before
// anything else runs, and firmware closes before settings because its close
// deliberately does not hand control back the way its BACK does.
static const struct {
  bool (*active)(void);
  void (*close)(void);       // NULL: nothing to tear down, only to notice
  bool owns_touch;           // LVGL buttons; the game must not read the same finger
  bool holds_lock_off;       // exempt from the idle auto-lock, on purpose
  // "Exempt" must not mean "forever" when a SECRET is idling on the glass.
  // secret_idle_ms is that screen's own deadline; 0 is exempt and contributes
  // NOTHING to the countdown -- never an instant expiry, or the RECOVER row
  // below strands the last copy of a seed, which is the bug this registry
  // exists to prevent. idle_expire wipes the secret or drops the screen; it
  // never fires a done callback and never touches the seed staging.
  // idle_needs_session: the same wizard runs inside setup (nothing to lock,
  // the staged seed lives behind it) and from Settings (session key live);
  // the deadline only counts in the second case.
  uint32_t secret_idle_ms;
  bool idle_needs_session;
  // idle_keeps_session: expiry wipes this row's secret and stops there. The
  // ordinary expiry locks an open session afterwards, which is right for a
  // typed passphrase and fatal for RECOVER -- the lock would close the one
  // screen naming a staged seed that may exist nowhere else. A row that
  // holds the last copy sets this, and its expiry is a wipe, not a teardown.
  bool idle_keeps_session;
  void (*idle_expire)(void);
} SCREENS[] = {
  // Wizards and login. They own the touch AND hold the clock off: writing
  // twelve words onto paper takes minutes of a screen nobody is touching.
  // The login is the exception that proves it: a typed passphrase is not a
  // thing to read slowly, so it alone gets a short deadline at every stage.
  // The deadline is suppressed while the RECOVER screen is up: its retry
  // keeps the passphrase in s_pass, and a wipe would make TRY AGAIN open an
  // empty-passphrase keys beneath the stale fingerprint.
  { kiss_ui_login_deadline_active, NULL,         true,  true,  120000, false, false, kiss_ui_idle_wipe },
  { kiss_setup_active,     NULL,                  true,  true,  0,      false, false, NULL },
  // The same wizard when Settings opened it (the backup check): typing words
  // still holds the lock off, but no longer for ever. Five minutes, like the
  // two ways in wizards below, then the lock takes it.
  { kiss_setup_session_active, NULL,              true,  true,  300000, true,  false, kiss_setup_lock_close },
  { kiss_duress_ui_active, NULL,                  true,  true,  300000, true,  false, kiss_duress_ui_lock_close },
  { kiss_yubikey_ui_active, NULL,                 true,  true,  300000, true,  false, kiss_yubikey_ui_lock_close },
  { kiss_word_ui_active,   NULL,                  true,  true,  300000, true,  false, kiss_word_ui_lock_close },
  // The commit-failed RECOVER screen, and the words screen it opens. Same
  // two trues for the same reason, plus one of its own: the staged seed it
  // names may be the last copy anywhere, so it registers no close -- the
  // lock must neither fire under it nor take it away.
  //
  // Its deadline is the passphrase alone. The words behind SHOW WORDS have
  // no deadline and must not gain one; the typed passphrase the retry keeps
  // is a different thing, and leaving it in RAM for as long as the screen
  // stands was the one place on the device where a secret idled forever.
  // Five minutes is what the other read-slowly screens already use. On
  // expiry the wipe touches nothing else, and TRY AGAIN asks for the
  // passphrase again instead of opening keys nobody chose.
  { kiss_ui_recover_active, NULL,                 true,  true,  300000, false, true,  kiss_ui_idle_wipe },
  // Home sub-screens. They own the touch and the lock takes them away.
  { kiss_scan_active,      kiss_scan_close,     true,  false, 0, false, false, NULL },
  { kiss_sign_active,      kiss_sign_close,     true,  false, 0, false, false, NULL },
  { kiss_ecash_ui_active,  kiss_ecash_ui_close, true,  false, 0, false, false, NULL },
  { kiss_recv_active,      kiss_recv_close,     true,  false, 0, false, false, NULL },
  { kiss_info_active,      kiss_info_close,     true,  false, 0, false, false, NULL },
  { kiss_fw_ui_active,     kiss_fw_ui_close,    true,  false, 0, false, false, NULL },
  { kiss_rngaudit_active,  kiss_rngaudit_close, true,  false, 0, false, false, NULL },
  { kiss_settings_active,  kiss_settings_close, true,  false, 0, false, false, NULL },
};
#define N_SCREENS (sizeof SCREENS / sizeof SCREENS[0])

#if KISS_GAME_CATCHUP
// The GAME_STEP_MS steps the wall clock has run since the last one taken,
// counted against a mark that moves by whole steps, so the remainder of one
// call is paid by the next. A call that comes early takes none: the timer
// runs every TICK_MS, a little faster than a step. Past GAME_MAX_STEPS the
// mark restarts at now. The mark only moves in play, so the first call of a
// round, or the first after a screen that held the game off, finds it stale
// and takes GAME_MAX_STEPS.
static int game_steps_owed(void) {
  static uint32_t s_step_at;
  uint32_t now = lv_tick_get();
  int steps = (int)((int32_t)(now - s_step_at) / GAME_STEP_MS);
  if (steps < 1) return 0;
  if (steps > GAME_MAX_STEPS) {
    s_step_at = now;
    return GAME_MAX_STEPS;
  }
  s_step_at += (uint32_t)steps * GAME_STEP_MS;
  return steps;
}
#endif

static void game_tick(lv_timer_t *t) {
  (void)t;
  int tx = 0, ty = 0;
  bool pressed = read_touch(&tx, &ty);
  if (pressed) rng_seed(tx, ty);   // consumes no randomness; ahead of every branch

  // A prepared session nobody is going to open, freed the moment its task is
  // done writing it. Above every early return below: the ask can outlive the
  // menu (the login is already up by then), and the key must not outlive it.
#ifdef SIMULATOR
  if (s_sim_prep_ticks && --s_sim_prep_ticks == 0) s_prep = PREP_DONE;
#endif
  if (s_prep_drop && s_prep != PREP_RUN) prep_drop();
  // ...and the opposite: a home already up, waiting for the same task.
  if (s_open_pending && s_prep == PREP_DONE) session_land();

  // Swallow the rest of the touch that opened a screen. Above every early
  // return below, because the screens this protects -- the setup wizard, the
  // login -- are exactly the ones that make game_tick bail out immediately.
  //
  // WHILE PRESSED ONLY, and re-armed every tick. lv_indev_wait_release clears
  // its own flag on the next press cycle, so arming it once skips a single
  // frame and LVGL resolves on the frame after; that is why the one-shot
  // attempts at screen-creation time did nothing. Arming it after the finger is
  // up is the opposite mistake -- the flag would then be waiting to eat the
  // owner's next real tap.
  //
  // Cleared the instant the finger is up, with no quiet period. The MULTI-STROKE
  // case -- the decoy opens on a lift and the next stroke of the same word lands
  // milliseconds later -- is already handled by the 400ms in the s_home_on
  // branch below, which is the only situation it can happen in. Holding the flag
  // here for a grace period as well would swallow a real tap: the screens this
  // protects are ones the owner starts using immediately, and the setup chooser
  // lost its first tap to exactly that.
  if (s_home_swallow) {
    if (pressed) {
      for (lv_indev_t *d = lv_indev_get_next(NULL); d; d = lv_indev_get_next(d))
        lv_indev_wait_release(d);
      s_home_swallow_t = lv_tick_get();
    } else if (!s_home_on) {
      s_home_swallow = false;      // the home's own branch owns its timing
    }
  }

  // kiss_word_ui_active was MISSING here, and it is the one screen on the
  // device where the owner drags a finger across the panel on purpose. Without
  // it the game's sampler read the same strokes the writing canvas was reading,
  // and its own recogniser then opened whatever was under them -- the walk
  // caught it opening Receive and the Sign chooser UNDERNEATH a write screen
  // that still looked correct. Nothing had ever drawn on that screen: it had no
  // walk stop, which is the only reason a bug this loud survived.
  bool lock_held_off = false;
  for (size_t i = 0; i < N_SCREENS; i++)
    if (SCREENS[i].holds_lock_off && SCREENS[i].active()) { lock_held_off = true; break; }
  // A screen closing UNDER THE FINGER hands the game a finger it never saw go
  // down. CANCEL on the setup wizard is the case that shows it: the tap
  // deletes the wizard, this gate goes false on the same release, and the game
  // reads a lone lift as "a tap on the menu" and starts playing. So a keyless
  // owner who backed out of setup did not land on the cover at all -- they
  // landed in a round of Fruit Island, one step further from the signer than
  // the fault everyone was describing.
  //
  // General rather than a carve-out for the wizard: every screen with
  // holds_lock_off can be closed by a control near the bottom of the glass,
  // and each one was a single release away from the same thing.
  //
  // s_gest_swallow ONLY while the finger is still down. The flag is cleared on
  // the next LIFT, so arming it after the finger is already up leaves it
  // waiting to eat the owner's next stroke -- and on this screen that stroke
  // is the first leg of their unlock word. Once the hand is off the glass
  // there is nothing left to swallow: dropping s_prev_press says "that lift
  // was not a tap" for this release only, and nothing carries into the next.
  static bool s_prev_held;
  if (s_prev_held && !lock_held_off) {
    s_gn = 0; s_strokes = 0;
    cover_pending_clear();
    if (pressed) s_gest_swallow = true;  // that finger belonged to the screen
    else         s_prev_press = false;   // it already left: not a tap either
  }
  s_prev_held = lock_held_off;
  if (lock_held_off) {                                        // login/wizard own the touch
    // The menu is buried; its fruit must stop drifting. This is the hook and not
    // the menu panel's hidden flag because the wizard opens OVER the menu with
    // the panel still visible, which is how the drift reached the camera preview
    // in the first place. Idempotent, so running it every tick costs one bool.
    menu_idle_drift_stop();
    // VERIFY BACKUP runs the setup module DURING a session; keep the idle clock
    // fresh so finishing a long word-entry doesn't insta-lock on return.
    if (s_home_on && pressed) s_home_act_t = lv_tick_get();

    // The secret-idle deadline. Held-off rows are exempt from the auto-lock on
    // purpose, but a typed passphrase or a half-enrolled unlock word is a
    // secret sitting on powered glass, and its row carries its own deadline.
    // Rows at 0 contribute nothing (exempt means exempt -- a min() over the
    // zeros would expire the RECOVER screen instantly, stranding the last copy
    // of a seed). The clock resets on any touch and whenever the set of
    // deadline rows changes, so a screen never inherits the previous screen's
    // spent minutes. Expiry runs each due row's idle_expire -- wipe or drop,
    // never a done callback -- and then locks only a session actually open,
    // through the same close loop the auto-lock uses.
    uint32_t deadline = 0, rows = 0;
    for (size_t i = 0; i < N_SCREENS; i++) {
      if (!SCREENS[i].secret_idle_ms || !SCREENS[i].active()) continue;
      if (SCREENS[i].idle_needs_session && !s_home_on) continue;
      rows |= 1u << i;
      if (!deadline || SCREENS[i].secret_idle_ms < deadline)
        deadline = SCREENS[i].secret_idle_ms;
    }
    if (rows != s_secret_rows || pressed) {
      s_secret_rows = rows;
      s_secret_act_t = lv_tick_get();
    } else if (deadline && lv_tick_elaps(s_secret_act_t) > deadline) {
      bool keep_session = false;
      for (size_t i = 0; i < N_SCREENS; i++)
        if ((rows & (1u << i)) &&
            lv_tick_elaps(s_secret_act_t) > SCREENS[i].secret_idle_ms) {
          SCREENS[i].idle_expire();
          // One expired row is enough to stop the lock: it is up because it
          // holds the last copy of something, and locking would take the
          // screen naming it away. Its secret is already gone.
          keep_session |= SCREENS[i].idle_keeps_session;
        }
      if (s_home_on && !keep_session) {
        for (size_t i = 0; i < N_SCREENS; i++)
          if (SCREENS[i].close && SCREENS[i].active())
            SCREENS[i].close();
        kiss_lock();
      }
      s_secret_act_t = lv_tick_get();
    }

    s_prev_press = pressed;          // (LVGL indev); the game must not also see it
    return;                          // (and are exempt from auto-lock: writing the
  }                                  //  backup words down takes minutes, untouched)

  // The owner's door, held to the decoy's timing. Everything is swallowed until
  // it opens: the points are gone, so a tap landing in here would otherwise
  // reach the menu's "tap to play" branch and start a game under the login.
  if (s_real_pending) {
    // Neither door waits on the spare's derivation now -- this one never wanted
    // it, and the other opens over the top of it. Both are the window and
    // nothing else, which is what made the window worth shortening.
    if (lv_tick_elaps(s_real_at) >= COVER_OPEN_DELAY_MS) {
      s_real_pending = false;
      s_gest_idle = 0;
      kiss_login_open(kiss_start);
    }
    s_prev_press = pressed;
    return;
  }

  if (s_home_on) {                              // on the home: tap the KISS logo to lock
    // Drawn, but not yet a signer. Every tile behind this reads a session that
    // does not exist for another few hundred milliseconds. s_home_swallow would
    // cover most of it by accident; this covers it on purpose.
    if (s_open_pending) {
      s_home_act_t = lv_tick_get();
      s_prev_press = pressed;
      return;
    }
    // A Satochip card session. Taking the card out locks: the keys were never
    // here, and a signer showing a wallet whose card has left would be naming
    // keys nothing can sign for. And nothing locks while the card's worker is
    // mid sign, because the lock frees the transaction it is reading.
    if (kiss_session_card()) {
      if (kiss_cardtask_state() == CT_REMOVED && !kiss_cardtask_busy()) {
        if (s_lock_warn) { lv_obj_delete(s_lock_warn); s_lock_warn = NULL; }
        for (size_t i = 0; i < N_SCREENS; i++)
          if (SCREENS[i].close && SCREENS[i].active())
            SCREENS[i].close();
        kiss_lock();
        s_prev_press = pressed;
        return;
      }
      if (kiss_cardtask_busy()) {
        s_home_act_t = lv_tick_get();
        s_prev_press = pressed;
        return;
      }
    }
    // Waiting for a plain finger-lift is not enough: the decoy opens ON a lift
    // (the end of one stroke), so the flag would clear before the NEXT stroke
    // of the same word arrived -- and that stroke is the one that lands on a
    // tile. Swallow until the panel has actually been quiet.
    if (s_home_swallow) {
      if (pressed) s_home_swallow_t = lv_tick_get();
      else if (lv_tick_elaps(s_home_swallow_t) > 400) s_home_swallow = false;
      s_home_act_t = lv_tick_get();
      s_prev_press = pressed;
      return;
    }
    if (pressed) {
      s_home_act_t = lv_tick_get();  // any touch anywhere resets the clock
      if (s_lock_warn) { lv_obj_delete(s_lock_warn); s_lock_warn = NULL; }
    }
    else if (lv_tick_elaps(s_home_act_t) > autolock_ms()) {
      if (s_lock_warn) { lv_obj_delete(s_lock_warn); s_lock_warn = NULL; }
      // Everything the registry says the lock owns, in the order it lists them:
      // the camera stops first, and firmware goes before settings because its
      // close deliberately does not hand control back the way its BACK does. A
      // screen is torn down here by having a row, which is the point of the row.
      for (size_t i = 0; i < N_SCREENS; i++)
        if (SCREENS[i].close && SCREENS[i].active())
          SCREENS[i].close();
      kiss_lock();                              // session key leaves RAM
      s_prev_press = pressed;
      return;
    }
    else if (lv_tick_elaps(s_home_act_t) > autolock_ms() - 30000 &&
             !s_lock_warn) {
      // The lock announces itself. Without this, five quiet minutes ended in
      // the screen simply becoming the game -- correct, and indistinguishable
      // from a crash for someone mid-read on an explainer, which is the one
      // way to be idle while USING the device. Thirty seconds of notice turns
      // the surprise into a choice: any touch anywhere keeps the session (the
      // same touch that always reset the clock), and ignoring it locks as
      // before. On the top layer, so it floats over whatever screen is up and
      // needs no screen's cooperation; deleted on the touch that dismisses it,
      // on the lock it precedes, and by kiss_lock's own layer sweep.
      // A DIM, not just a toast -- the idiom every phone taught: a darkened
      // screen means "about to sleep" before any word is read, in every
      // locale. The scrim is also the safety half of the design. The raw
      // handler above dismisses on any press, but that same press flows on
      // into LVGL and lands on whatever control is under the finger -- so
      // "tap to stay open" was an invitation to press a live row, or start a
      // hold, blind. CLICKABLE on the scrim swallows the press before any
      // control beneath sees it: the waking tap wakes, and does nothing else.
      // (The dismiss itself never depended on LVGL -- the handler reads the
      // panel directly -- which is why swallowing costs nothing.)
      s_lock_warn = lv_obj_create(lv_layer_top());
      lv_obj_remove_style_all(s_lock_warn);
      lv_obj_set_size(s_lock_warn, LV_PCT(100), LV_PCT(100));
      lv_obj_set_style_bg_color(s_lock_warn, lv_color_black(), 0);
      lv_obj_set_style_bg_opa(s_lock_warn, LV_OPA_60, 0);
      lv_obj_add_flag(s_lock_warn, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_remove_flag(s_lock_warn, LV_OBJ_FLAG_SCROLLABLE);
      // A BAR, not a pill, and the full width of the glass. The pill was
      // 420px hard coded with the label centred inside it, and the English
      // string measures 420px at font23 -- so it shipped reading "ocking
      // soon. tap to stay open", clipped at BOTH ends, and every locale
      // longer than English was worse. A box sized to a number is a box that
      // fits one string; this one is sized to the screen, so nothing it is
      // handed can overflow it.
      //
      // It also stops being an outlined rounded rectangle. That shape is
      // gone from this device and the bar wears what the chrome strip wears:
      // panel fill, one hairline where it meets the page, and the warning
      // colour carried by the mark and the words rather than by a border
      // drawn around them.
      lv_obj_t *card = lv_obj_create(s_lock_warn);
      lv_obj_remove_style_all(card);
      lv_obj_set_size(card, LV_PCT(100), SY(56));
      lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 0);
      lv_obj_set_style_bg_color(card, WT_PANEL, 0);
      lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
      lv_obj_set_style_border_width(card, 1, 0);
      lv_obj_set_style_border_color(card, WT_HAIR, 0);
      lv_obj_set_style_border_side(card, LV_BORDER_SIDE_BOTTOM, 0);
      lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
      lv_obj_set_flex_align(card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                            LV_FLEX_ALIGN_CENTER);
      lv_obj_set_style_pad_column(card, SX(12), 0);
      lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
      lv_obj_t *mk = lv_label_create(card);          // marks before words
      lv_label_set_text(mk, LV_SYMBOL_WARNING);
      lv_obj_set_style_text_font(mk, wt_font23(), 0);
      lv_obj_set_style_text_color(mk, WT_WARN, 0);
      lv_obj_t *l = lv_label_create(card);
      lv_label_set_text(l, tr(STR_C_LOCK_SOON));
      lv_obj_set_style_text_font(l, wt_font23(), 0);
      lv_obj_set_style_text_color(l, WT_WARN, 0);
    }
    // The scan screen gets one escape that does NOT go through LVGL. Its own
    // CLOSE is an LVGL control, and while the camera streams it is painted over
    // by a direct-to-panel video path; on a real board that button did nothing
    // and the only way out was pulling the power. This handler reads the same
    // touch the unlock gesture reads, so it is on a path known to work here.
    // Same top-left corner CANCEL once occupied, so nothing new has to be learned.
    if (kiss_scan_active() && pressed && !s_prev_press && tx < SX(200) && ty < SY(110)) {
      kiss_scan_cancel();
      s_prev_press = pressed;
      return;
    }
    // NO corner lock on home sub-screens, and no × drawn in that corner.
    // SWEEP-01 edit 4 put one on all four of them, reasoning that H_EXIT_HINT
    // promises the gesture works "any time". The owner's answer, having lived
    // with it: every one of those screens has a BACK, BACK is the way out people
    // reach for, and a second unlabelled exit that skips past the level above and
    // lands in the GAME is a way to lose your place by brushing the glass.
    //
    // The two corners that survive both earn it. Above: the scan screen, where
    // the CANCEL control is LVGL and the live camera paints over LVGL, so on a real
    // board that control can be dead and this is the only escape. Below: the home,
    // which has no BACK to reach for.
    // Same table, the other question it answers. The firmware screen was absent
    // here as well as from the lock, so the game's own sampler read the finger
    // holding INSTALL and its recogniser opened whatever sat under the stroke.
    // s_fp_card is not a screen module -- it is a card built inline on the home
    // -- so it keeps its own test.
    bool owned = s_fp_card;
    for (size_t i = 0; !owned && i < N_SCREENS; i++)
      if (SCREENS[i].owns_touch && SCREENS[i].active()) owned = true;
    if (owned) {
      s_prev_press = pressed;            // home sub-screens own the touch (LVGL buttons)
      return;
    }
#ifndef SIMULATOR
    // camera spike (step 2): the Sign tile opens the live view (Sign = scan a QR
    // later, so the camera belongs here). While live: top-left corner CLOSES the
    // camera (the idle lock is suspended so a stray gesture can't dump you to the
    // game), top-right corner cycles the orientation finder, vertical drag on
    // either screen edge zooms, and taps elsewhere do nothing.
    static int s_zoom_anchor; static bool s_zoom_drag;
    if (camera_spike_check_died()) {                          // stream errored out:
      lv_obj_invalidate(lv_screen_active());                  // repaint the home UI
      if (s_cam_lbl) lv_label_set_text(s_cam_lbl, camera_spike_status());
    }
    bool cam_on = camera_spike_is_on();
    // hot-plug SD indicator: while idle on the home screen, poll for a card and
    // briefly flash "SD card ready" in the bottom-center slot on INSERT (a short
    // toast, not an always-on label). Cheap when a card is mounted; a mount
    // attempt (only when none is present) can briefly block, but the home art is
    // static so a hitch never shows.
    static int s_sd_tick; static bool s_sd_present; static int s_sd_toast;
    // NO LOCAL COPY of s_sd_badge_live. There was one here, and it shadowed
    // the file scope flag at the top of this file -- so sd_badge_sync() set
    // that one and the breathe below read this one, which nothing ever
    // assigned. The badge has never breathed on a device. It renders
    // identically in the simulator, so no frame, walk or overlap check
    // could have had an opinion; -Wshadow on the device build found it.
    if (!cam_on && ++s_sd_tick >= 90) {              // poll ~1.5s at TICK_MS
      s_sd_tick = 0;
      bool present = platform_sd_probe() != 0;
      if (present && !s_sd_present && s_cam_lbl) {   // just inserted: show the toast
        lv_label_set_text(s_cam_lbl, tr(STR_S_SD_READY));
        lv_obj_set_style_text_color(s_cam_lbl, wt_accent(), 0);
        s_sd_toast = 3;                              // ~3 polls (~4.5s) then fade
      } else if (s_sd_toast > 0 && --s_sd_toast == 0 && s_cam_lbl) {
        lv_label_set_text(s_cam_lbl, "");
        lv_obj_set_style_text_color(s_cam_lbl, WT_MUT, 0);  // reset: no green leak
      }
      s_sd_present = present;
      sd_badge_sync(present);                        // persistent SD-storage badge
#if KISS_PMIC
      batt_badge_sync();                             // after it: it stands beside it
#endif
    }
    // Gentle opacity breathe on the SD badge while the card is present, so it
    // reads as a live link to the card rather than a static label. Opacity only
    // (never transform_scale), so it forces no draw layer.
    if (s_sd_badge_live) {
      static uint32_t sd_anim;
      uint32_t ph = ++sd_anim % 120;                 // ~2s loop at TICK_MS
      uint32_t tri = ph < 60 ? ph : 120 - ph;        // 0..60..0
      lv_obj_set_style_opa(s_sd_badge, (lv_opa_t)(180 + tri * 75 / 60), 0);
    }
    // A new press arms at most one of the three below, so it starts from none.
    // They are cleared on the lift that fires them and nowhere else, so a press
    // whose lift this block never saw (the page changed under the finger)
    // fired at the NEXT lift instead and left the newer press armed for the
    // one after: the wrong thing opened, one tap late.
    if (pressed && !s_prev_press) { s_fp_pend = false; s_theme_pend = false; s_tile_pend = 0; }
    if (!cam_on && pressed && !s_prev_press && tx < SX(88) && ty < SY(88)) {
      kiss_lock();
    } else if (cam_on) {
      bool zoom_zone = (tx >= SX(680) || tx <= SX(120)) && ty > SY(120);
      if (pressed && (s_zoom_drag || zoom_zone)) {            // edge drag = zoom
        if (!s_prev_press) { s_zoom_anchor = ty; s_zoom_drag = true; }
        else if (s_zoom_drag) {
          while (s_zoom_anchor - ty >= SY(60)) { camera_spike_zoom(+1); s_zoom_anchor -= SY(60); }
          while (ty - s_zoom_anchor >= SY(60)) { camera_spike_zoom(-1); s_zoom_anchor += SY(60); }
        }
      } else if (pressed && !s_prev_press && ty < SY(110)) {
        if (tx < SX(200)) {                                       // top-left: close camera
          camera_spike_toggle(s_home, kiss_board_i2c_bus());
          if (s_cam_lbl) lv_label_set_text(s_cam_lbl, "");    // don't leave dev status on home
        } else if (tx >= SX(600)) {                               // top-right: orientation
          camera_spike_cycle_orientation();
        }
      }
    } else if (pressed && !s_prev_press && tx >= HOME_CHIP_HIT_X && ty < SY(110)) {
      s_fp_pend = true;                  // fingerprint chip: open the card on release
    } else if (pressed && !s_prev_press && tx >= s_theme_hx0 && ty >= s_theme_hy0) {
      s_theme_pend = true;               // theme tag: the next theme on release
    } else if (pressed && !s_prev_press &&
               TILE_HIT(0, 40, 220) && ty >= SY(140) && ty <= SY(340)) {  // Sign tile
      s_tile_pend = 1;
    } else if (pressed && !s_prev_press &&
               TILE_HIT(1, 230, 390) && ty >= SY(140) && ty <= SY(340)) { // Receive tile
      s_tile_pend = 2;
    } else if (pressed && !s_prev_press &&
               TILE_HIT(2, 410, 570) && ty >= SY(140) && ty <= SY(340)) { // Keys tile: export
      s_tile_pend = 3;
    } else if (pressed && !s_prev_press &&
               TILE_HIT(3, 590, 750) && ty >= SY(140) && ty <= SY(340)) { // Settings tile
      s_tile_pend = 4;
    } else if (!pressed && s_prev_press && s_fp_pend) {           // finger lifted: card
      s_fp_pend = false;
      fp_card_open();
    } else if (!pressed && s_prev_press && s_theme_pend) {        // finger lifted: next theme
      s_theme_pend = false;
      kiss_settings_theme_next();        // the Settings swatch's own step, stored
      kiss_home_refresh();               // and this page repaints where it stands
    } else if (!pressed && s_prev_press && s_tile_pend) {          // finger lifted: open
      int tile = s_tile_pend;                        // not 't': that is the timer
      s_tile_pend = 0;
      if (tile == 1) kiss_sign_open(lv_screen_active());
      else if (tile == 2) kiss_recv_open(lv_screen_active());
      else if (tile == 3) kiss_info_open(lv_screen_active());
      else kiss_settings_open(lv_screen_active());
    }
    if (!pressed) s_zoom_drag = false;
#else
    // As above: a new press starts from nothing pending.
    if (pressed && !s_prev_press) { s_fp_pend = false; s_theme_pend = false; s_tile_pend = 0; }
    if (pressed && !s_prev_press && tx < SX(88) && ty < SY(88)) kiss_lock();
    else if (pressed && !s_prev_press && tx >= HOME_CHIP_HIT_X && ty < SY(110))
      s_fp_pend = true;                  // fingerprint chip: open the card on release
    else if (pressed && !s_prev_press && tx >= s_theme_hx0 && ty >= s_theme_hy0)
      s_theme_pend = true;               // theme tag: the next theme on release
    else if (pressed && !s_prev_press && TILE_HIT(0, 40, 220) && ty >= SY(140) && ty <= SY(340))
      s_tile_pend = 1;
    else if (pressed && !s_prev_press && TILE_HIT(1, 230, 390) && ty >= SY(140) && ty <= SY(340))
      s_tile_pend = 2;
    else if (pressed && !s_prev_press && TILE_HIT(2, 410, 570) && ty >= SY(140) && ty <= SY(340))
      s_tile_pend = 3;
    else if (pressed && !s_prev_press && TILE_HIT(3, 590, 750) && ty >= SY(140) && ty <= SY(340))
      s_tile_pend = 4;
    else if (!pressed && s_prev_press && s_fp_pend) {
      s_fp_pend = false;
      fp_card_open();
    } else if (!pressed && s_prev_press && s_theme_pend) {
      s_theme_pend = false;
      kiss_settings_theme_next();
      kiss_home_refresh();
    } else if (!pressed && s_prev_press && s_tile_pend) {
      int t = s_tile_pend;
      s_tile_pend = 0;
      if (t == 1) kiss_sign_open(lv_screen_active());
      else if (t == 2) kiss_recv_open(lv_screen_active());
      else if (t == 3) kiss_info_open(lv_screen_active());
      else kiss_settings_open(lv_screen_active());
    }
#endif
    s_prev_press = pressed;
    return;
  }

  if (s_state != ST_PLAY) {
    if (pressed) {
      if (s_saver_on) { saver_hide(); s_gest_swallow = true; s_gn = 0; s_strokes = 0; cover_pending_clear(); }  // wake saver
      else if (!s_gest_swallow) {
        if (!s_prev_press) {                            // a new stroke begins
          // ...but NOT while the word is already matched and waiting for a
          // modifier. An underline, a strike, a circle -- every one of them
          // begins at the LEFT edge of the word it modifies, which is exactly
          // what this heuristic reads as "starting a fresh K". It threw the
          // whole draw away and the configured stroke could never land.
          //
          // And NOT when the owner has a word of their own. This heuristic is
          // built on KISS being written left to right; free marks are drawn
          // wherever there is room, so a second mark to the left of the first
          // is ordinary rather than a restart. It threw away every custom word
          // whose marks were not in left-to-right order, which is most of them.
          // What still catches a genuinely abandoned attempt on those devices
          // is the same thing that always did: the idle clear.
          if (s_gn > 0 && !s_cover_pending &&
              !gw_stored_any()) {                      // drop a stale prior attempt if this stroke
            int mx = -9999;                             // starts well LEFT of how far right we'd
            for (int i = 0; i < s_gn; i++)              // reached: KISS is drawn L->R, so only a
              if (s_gpt[i].x > mx) mx = s_gpt[i].x;     // RESTART (a fresh K) begins far to the left.
            if (tx < mx - SX(160)) { s_gn = 0; s_strokes = 0; }  // -> no points bleeding between tries
          }
          s_stroke_n0 = s_gn; s_strokes++;
        }
        // Decimate: store a sample only when it actually MOVED (>=10px) from the
        // last stored point. Samples arrive every tick (~60/s), so without this a
        // slow, careful draw fills the buffer in ~2.5s and the trailing letters
        // are silently dropped -- the classic "I drew KISS perfectly and nothing
        // happened" failure. Decimation bounds points by ink length, not time.
        // The 10px is the wide canvas's; a smaller board keeps the same ink
        // fraction, or its letters lose the samples the recogniser counts.
        if (s_gn < GEST_MAX &&
            (s_gn == s_stroke_n0 ||
             LV_ABS(tx - s_gpt[s_gn - 1].x) >= SX(10) ||
             LV_ABS(ty - s_gpt[s_gn - 1].y) >= SY(10))) {
          s_gpt[s_gn].x = tx; s_gpt[s_gn].y = ty;
          s_gid[s_gn] = (uint8_t)s_strokes; s_gn++;
        }
      }
      s_gest_idle = 0; s_idle_ms = 0;
    } else {
      if (s_prev_press) {                                    // a touch just lifted
        if (s_gest_swallow) { s_gest_swallow = false; s_gn = 0; s_strokes = 0;
                                cover_pending_clear(); s_real_pending = false; }
        else {
          int x0 = 9999, x1 = -9999, y0 = 9999, y1 = -9999;  // bbox of THIS stroke
          for (int i = s_stroke_n0; i < s_gn; i++) {
            if (s_gpt[i].x < x0) x0 = s_gpt[i].x;
            if (s_gpt[i].x > x1) x1 = s_gpt[i].x;
            if (s_gpt[i].y < y0) y0 = s_gpt[i].y;
            if (s_gpt[i].y > y1) y1 = s_gpt[i].y;
          }
          // A finger that rolls under TAP_BOX pixels is a tap. The box is a
          // physical size, a couple of millimetres of skin, and the small
          // board's glass has FEWER pixels per millimetre than the wide one
          // (about 6.5 against 8.4), so the wide number already covers the
          // same roll there and it does not scale. Scaled with the canvas it
          // read 13 px, a quarter tighter in millimetres than the wide board,
          // and the first flash of this layout came back with the game-over
          // buttons dead to taps. A stroke that short means nothing to any
          // recogniser (the smallest mark is SX(80)), so nothing is lost.
          bool tap = (s_stroke_n0 == 0 && x1 - x0 < TAP_BOX && y1 - y0 < TAP_BOX);
#ifndef SIMULATOR
          // The first lifts after boot, so a dead button can be read off the
          // serial log as "stroke" against "tap" without a second flash.
          static int lifts_logged;
          if (lifts_logged < 16) {
            lifts_logged++;
            ESP_LOGI(TAG, "gesture: lift, %d point(s), box %dx%d, %s", s_gn - s_stroke_n0,
                     x1 - x0, y1 - y0, tap ? "tap" : "stroke");
          }
#endif
          if (tap && s_state == ST_OVER) {
            // baked buttons (coords from gameover_mock.py, padded): PLAY AGAIN
            // restarts; the MENU button -- and any stray tap -- returns to the menu
            if (x1 >= SX(220) && x1 <= SX(580) && y1 >= SY(356) && y1 <= SY(458)) start_game();
            else go_menu();
            s_gn = 0; s_strokes = 0;
          } else if (tap) {
            // The two tap way in, and only where the coins are not real. The
            // corner has to stop starting the game as well as answer the pair:
            // a first tap that launched Fruit Island would leave ST_MENU before
            // the second one arrived, and the collector is skipped in ST_PLAY.
            if (kiss_testnet() && s_state == ST_MENU && cw_quick_zone(x1, y1)) {
              if (cw_quick_tap(x1, y1, lv_tick_get())) open_door(WDR_DECOY, true);
              s_gn = 0; s_strokes = 0;
            } else {
              start_game(); s_gn = 0; s_strokes = 0;          // menu: a tap -> play
            }
          } else {
            int kind = unlock_kind();
            if (kind >= 0) open_door(kind, false);
          }                                                  // else: keep, await more strokes (3s clears)
        }
        s_gest_idle = 0;
      } else if (s_gn > 0) {                                 // mid-draw, finger up
        s_gest_idle += TICK_MS;
        // lv_tick, not the tick COUNT s_gest_idle keeps. The two doors are
        // meant to open on the same beat and the passphrase one has always
        // used lv_tick_elaps, so a stalled UI task already pushed this one
        // later than that one -- 540ms against 500ms with nothing else
        // running. It also has to survive the derivation now overlapping it.
        if (s_cover_pending && lv_tick_elaps(s_cover_at) >= COVER_OPEN_DELAY_MS) {
          s_cover_pending = false;                            // no modifier came: the spare
          kiss_open_decoy();                                  // ...whose keys are ready
          s_gn = 0; s_strokes = 0; s_gest_idle = 0;
        } else if (s_gest_idle >= 3000) {
          s_gn = 0; s_strokes = 0; cover_pending_clear();     // gave up -> clear (never starts game)
        }
      } else {
        s_idle_ms += TICK_MS;
        if (s_idle_ms >= IDLE_MS) saver_show();              // idle -> attract mode
      }
    }
    s_prev_press = pressed;
    return;
  }
  s_idle_ms = 0;
#if KISS_GAME_CATCHUP
  const int steps = game_steps_owed();
#endif
  // The banner lands when the combo ENDS, so a four-fruit swipe reads as one
  // "4 FRUIT +6" instead of four racing +1s.
  if (s_combo_n >= 2 && lv_tick_elaps(s_combo_t) > COMBO_MS) {
    int nn = s_combo_n > COMBO_MAX ? COMBO_MAX : s_combo_n;
    int bonus = COMBO_BONUS[nn];
    s_score += bonus;
    lv_label_set_text_fmt(s_score_lbl, "%d", s_score);
    char b[28];
    snprintf(b, sizeof b, "%d FRUIT  +%d", s_combo_n, bonus);
    score_popup((int)s_combo_x - SX(60), (int)s_combo_y - SY(30), b, 0xFFD23A);
    s_combo_n = 0;
  }
  if (s_frenzy_ms > 0) {
#if KISS_GAME_CATCHUP
    const uint32_t spent = (uint32_t)steps * GAME_STEP_MS;   // frenzy is wall clock
    s_frenzy_ms = (s_frenzy_ms > spent) ? s_frenzy_ms - spent : 0;
#else
    s_frenzy_ms = (s_frenzy_ms > TICK_MS) ? s_frenzy_ms - TICK_MS : 0;
#endif
  }
#if KISS_BLADE_LANDING
  if (pressed && !s_prev_press) blade_land();   // ahead of update_blade's point
#endif
  s_prev_press = pressed;

#if KISS_GAME_CATCHUP
  // One touch sample, several steps: the blade walks from the trail's newest
  // point to this sample a step at a time, so the trail still holds one point
  // per step, which is the spacing check_slices sweeps the fruit back along.
  // On a new press the newest point is where the finger landed (blade_land
  // above has just cleared the old stroke), so the walk starts there.
#if !KISS_BLADE_LANDING
#error "the catch-up's walk starts at the landing point: see blade_land"
#endif
  const bool sweep = pressed && s_trail_count > 0;
  const int x0 = sweep ? (int)s_trail[s_trail_count - 1].x : tx;
  const int y0 = sweep ? (int)s_trail[s_trail_count - 1].y : ty;
  for (int k = 1; k <= steps && s_state == ST_PLAY; k++) {
    update_blade(x0 + (tx - x0) * k / steps, y0 + (ty - y0) * k / steps, pressed);
    check_slices(pressed);
#else
  update_blade(tx, ty, pressed);
  check_slices(pressed);
#endif

  float fg = fruit_gravity(diff_progress());   // one read, not one per entity
  for (int i = 0; i < MAX_ENT; i++) {
    ent_t *e = &s_ent[i];
    if (!e->active) continue;
    e->vy += (e->kind == K_FRUIT) ? fg : THROW_Y(GRAVITY * 1.7f);  // debris falls faster -> clears the play area sooner
    if (e->av != 0.0f) {
      e->rot += e->av;
      if (e->rot >= 360.0f) e->rot -= 360.0f;
      else if (e->rot < 0.0f) e->rot += 360.0f;
    }
    e->x += e->vx;
    e->y += e->vy;
#if !KISS_GAME_CATCHUP
    place(e);
#endif
    bool gone = e->y > SCREEN_H + e->size + 8;
    // debris (halves/juice) is also culled off the sides/top so it never lingers in front of new fruit
    if (e->kind != K_FRUIT)
      gone = gone || e->x < -e->size - 8 || e->x > SCREEN_W + e->size + 8 || e->y < -e->size - 40;
    if (gone) {
      if (e->kind == K_FRUIT && !e->bomb && e->y > SCREEN_H) lose_life();  // a real fruit fell past the bottom
      if (e->obj) lv_obj_delete(e->obj);
      e->obj = NULL;
      e->active = false;
    }
  }
#if KISS_GAME_CATCHUP
  }
  // The objects move once, to where the last step left them: one box each
  // per call, as on the boards that take one step.
  blade_show();
  for (int i = 0; i < MAX_ENT; i++)
    if (s_ent[i].active) place(&s_ent[i]);
#endif
}

// A fixed period throwing one or two random fruit is a drizzle. The real game
// AUTHORS its throws: mostly small waves, an occasional big one, and quiet
// AFTER the big one so there is release as well as tension.
enum { WV_SINGLE, WV_ARC, WV_FOUNTAIN, WV_PINCER, WV_BIG };

static int pick_wave(float p) {
  int r = (int)rnd(100);
  if (r < 34) return WV_SINGLE;
  if (r < 56) return WV_ARC;
  if (r < 74) return WV_FOUNTAIN;
  if (r < 90) return WV_PINCER;
  return (p > 0.25f) ? WV_BIG : WV_SINGLE;   // big waves only once warmed up
}

static void spawn_tick(lv_timer_t *t) {
  if (s_state != ST_PLAY) return;
  float p = diff_progress();                   // 0 -> 1 smoothly over ~3.5 min

  if (s_frenzy_ms > 0) {                       // dense, no bombs, no patterns
    lv_timer_set_period(t, live_fruit() >= MAX_LIVE_FRUIT ? 260 : 130);
    s_wave_xn = 0;
    spawn_fruit_idx(pick_fruit());
    return;
  }
  if (s_wave_rest > 0) {                       // the breather after a big one
    s_wave_rest--;
    lv_timer_set_period(t, 520);
    return;
  }

  s_wave_xn = 0;                               // fresh set of separated lanes
  int w = pick_wave(p);

  // Hold the line at MAX_LIVE_FRUIT. A pattern that will not fit is thrown as
  // a single rather than half drawn, and with no room at all the wave is
  // skipped and tried again shortly. A thin second beats a laggy one.
  static const int WAVE_N[] = {1, 3, 3, 2, 5};
  int room = MAX_LIVE_FRUIT - live_fruit();
  if (room <= 0) { lv_timer_set_period(t, 260); return; }
  if (WAVE_N[w] > room) w = WV_SINGLE;
  float vy0 = -(float)launch_speed(p);
  int n;                                       // fruit this wave throws

  switch (w) {
    case WV_ARC: {                             // thrown left to right
      for (int i = 0; i < 3; i++)
        spawn_fruit_at(pick_fruit(), false,
                       THROW_X(140.0f) + i * ((SCREEN_W - THROW_X(280.0f)) / 2.0f),
                       (i - 1) * 1.4f, vy0 - i * 0.8f);
      n = 3;
    } break;
    case WV_FOUNTAIN: {                        // one point, fanning out
      float x = rnd_range(THROW_X(180), SCREEN_W - THROW_X(180));
      for (int i = 0; i < 3; i++)
        spawn_fruit_at(pick_fruit(), false, x, (i - 1) * 3.2f, vy0 - i * 1.2f);
      n = 3;
    } break;
    case WV_PINCER: {                          // opposite sides, crossing
      spawn_fruit_at(pick_fruit(), false, THROW_X(110), 2.6f, vy0);
      spawn_fruit_at(pick_fruit(), false, SCREEN_W - THROW_X(110), -2.6f, vy0 - 0.6f);
      n = 2;
    } break;
    case WV_BIG: {
      for (int i = 0; i < 5; i++)
        spawn_fruit_at(pick_fruit(), false,
                       THROW_X(90.0f) + i * ((SCREEN_W - THROW_X(180.0f)) / 4.0f),
                       (i - 2) * 1.1f, vy0 - (i % 2) * 1.6f);
      n = 5;
      s_wave_rest = 1;
    } break;
    default:
      spawn_fruit_idx(pick_fruit());
      n = 1;
      break;
  }

  // A wave that throws n fruit waits n times as long, on the SAME 820 -> 620ms
  // curve the game used before it had patterns at all.
  //
  // Shipped per wave, the patterns were not a new shape of throw, they were a
  // density rise nobody asked for: 1.9 fruit/s at the start against 1.2 before
  // (+57%), and 2.8 against 1.7 by mid game (+67%). Two things go wrong at
  // once. It is unreadable -- three fruit arrive as a clump and the bomb that
  // matters arrives inside it -- and it is past what the panel will push,
  // because a rotating sprite invalidates its rotated bounding box and those
  // merge: on the bench every flush was a full 800x48 band, 58 of them a
  // second, where the same scene without rotation flushed 240 sprite-sized
  // rects. Same pixels per second either way. Far fewer frames.
  int period = (int)((820 - 200 * p) * n);
  if (w == WV_BIG) period -= 520;              // s_wave_rest already pays that

  // Bombs per second, not per wave, and on the old 6 -> 34% ramp. A three
  // fruit wave that waits three times as long rolls a third as often, so the
  // per-wave form quietly halved the one thing making this game hard.
  if (w != WV_BIG && (int)rnd(100) < (int)((6 + 28 * p) * n))
    spawn_fruit_idx(BOMB_IDX);                 // never on a big wave: five
                                               // fruit and a bomb is not a
                                               // harder wave, it is an
                                               // unreadable one

  // Gold, rare, and never in the same wave as a big throw. NOT scaled by n
  // the way the bomb is: cutting one buys 3.2s of frenzy throw, so its rate is
  // per wave on purpose. Scaling it tripled how often the densest thing in the
  // game fired, and that is what "at 100 there is fruit everywhere" was.
  if (s_score > 20 && w != WV_BIG && (int)rnd(100) < 4)
    spawn_fruit_at(3, true, pick_spawn_x(), 0.0f, vy0 - 1.0f);

  lv_timer_set_period(t, period);
}

static void storage_locked_screen(lv_obj_t *root,
                                  kiss_settings_load_status_t status) {
  static const char *BODY =
      "Storage could not be opened. Your keys and any SD card device key "
      "may still be intact.\n\n"
      "Do not erase storage or set up again. Power off, then reinstall the "
      "same or a newer compatible firmware. Restore from your paper backup "
      "only if recovery is required.";
  char cause[112];
  snprintf(cause, sizeof cause, "CAUSE: %s  (code 0x%X)",
           kiss_settings_load_status_name(status),
           (unsigned)kiss_settings_load_error_code());

  // Nothing behind this page is built: no game touch timer, setup wizard,
  // home, or erase action exists on a failed-storage boot.
  lv_obj_clean(root);
  lv_obj_clear_flag(root, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scrollbar_mode(root, LV_SCROLLBAR_MODE_OFF);
  lv_obj_t *page = wt_screen(root, "STORAGE LOCKED",
                             "NON-DESTRUCTIVE SAFE MODE");
  lv_obj_set_style_text_color(wt_screen_title(page), WT_STOP, 0);
  lv_obj_t *body = wt_wraph(page, BODY, SX(48), SY(116), SX(704), SY(236));
  lv_obj_set_style_text_color(body, WT_INK, 0);
  lv_obj_t *code = wt_lbl(page, cause, SX(48), SY(398), wt_font14(), WT_WARN);
  lv_obj_set_width(code, SX(704));
  lv_label_set_long_mode(code, LV_LABEL_LONG_WRAP);
}

// Set by build_game, read by app_main's rollback gate below. A boot that lands
// on the safe-mode screen has built nothing behind it at all, and confirming
// the slot there would make a storage-broken image permanent -- which is the
// failure a reboot into the previous firmware undoes, since the thing that
// broke storage arrived with the update. Not guarded out for the sim: the same
// assignment runs there, and the harness that drives the safe-mode screen is
// what proves it is reached.
static bool s_storage_blocked;

#ifdef SIMULATOR
// Test seam, simulator only. The walk needs to tell "back on the cover MENU"
// from "playing a round", and the menu is baked artwork with no label in it --
// so a frame proves nothing a needle can read, which is exactly how CANCEL
// starting a game survived every gate this project has.
int kiss_game_state_for_test(void) { return s_state; }
bool kiss_home_on_for_test(void) { return s_home_on; }
#endif

void build_game(void) {  // non-static: the simulator harness calls this too
  // Here and not in app_main, so the simulator's card screen lands the same way
  kiss_setup_set_card_landing(card_landed);
  kiss_setup_set_seedcard_landing(seedcard_landed);
  // The baked art lives in flash as RLE and its descriptors start empty, so
  // this has to run before the first lv_image_set_src below (kiss_art.h says
  // why the art is compressed at all). It is free where it stands: nothing is
  // painted until the lv_timer_handler loop in app_main, so this only delays
  // first paint on a screen that is still black.
  //
  // A failure count is logged inside and deliberately not fatal -- an image
  // that could not be unpacked stays NULL and simply does not draw, which
  // costs the decoy its looks and costs the keys nothing.
  art_unpack_all();

  kiss_settings_load_status_t settings_status = kiss_settings_load();
  s_storage_blocked = settings_status != WSETTINGS_LOAD_OK;
  lv_obj_t *scr = lv_screen_active();
  if (settings_status != WSETTINGS_LOAD_OK) {
#ifndef SIMULATOR
    ESP_LOGE(TAG, "storage blocked: %s (0x%x)",
             kiss_settings_load_status_name(settings_status),
             (unsigned)kiss_settings_load_error_code());
#endif
    storage_locked_screen(scr, settings_status);
    return;
  }
  s_best = (int)kiss_game_best_load();   // opportunistic; never part of the gate

  // Match the signer's near-black blue and faint 46px grid. The tiny RGB565 tile
  // keeps flash use low; full-screen menu/saver/home artwork covers it outside PLAY.
  lv_obj_set_style_bg_color(scr, lv_color_hex(0x00080F), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_bg_image_src(scr, &img_game_bg, LV_PART_MAIN);
  lv_obj_set_style_bg_image_tiled(scr, true, LV_PART_MAIN);
  // fruit/popups animate past the edges; stop LVGL auto-scrolling the screen to chase them
  lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scrollbar_mode(scr, LV_SCROLLBAR_MODE_OFF);

  // ---- HUD (hidden until play) ----
  s_score_lbl = lv_label_create(scr);
  lv_label_set_text(s_score_lbl, "0");
  lv_obj_set_style_text_color(s_score_lbl, lv_color_hex(0xF6D157), LV_PART_MAIN);  // gold
  lv_obj_set_style_text_font(s_score_lbl, HUD_SCORE_FONT, LV_PART_MAIN);
  lv_obj_align(s_score_lbl, LV_ALIGN_TOP_LEFT, SX(22), SY(40));  // below top overscan, level with hearts
  lv_obj_add_flag(s_score_lbl, LV_OBJ_FLAG_HIDDEN);

  for (int i = 0; i < 3; i++) {
    s_hearts[i] = lv_image_create(scr);
    lv_image_set_src(s_hearts[i], &img_heart);
    lv_obj_align(s_hearts[i], LV_ALIGN_TOP_RIGHT, -SX(64) - (2 - i) * SX(44), SY(50));  // padded sprite + below overscan band
    lv_obj_add_flag(s_hearts[i], LV_OBJ_FLAG_HIDDEN);
  }

  // blade = soft blue glow underneath + bright white core on top (Fruit-Ninja style)
  s_blade_glow = lv_line_create(scr);
  lv_obj_set_style_line_color(s_blade_glow, lv_color_hex(0x8CC8FF), LV_PART_MAIN);
  lv_obj_set_style_line_width(s_blade_glow, 12, LV_PART_MAIN);  // soft Fruit-Ninja glow (now cheap: tight blade bbox)
  lv_obj_set_style_line_rounded(s_blade_glow, true, LV_PART_MAIN);
  lv_obj_set_style_line_opa(s_blade_glow, 90, LV_PART_MAIN);
  lv_obj_add_flag(s_blade_glow, LV_OBJ_FLAG_HIDDEN);

  s_blade = lv_line_create(scr);
  lv_obj_set_style_line_color(s_blade, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
  lv_obj_set_style_line_width(s_blade, 5, LV_PART_MAIN);
  lv_obj_set_style_line_rounded(s_blade, true, LV_PART_MAIN);
  lv_obj_add_flag(s_blade, LV_OBJ_FLAG_HIDDEN);

  // ---- main menu: baked backdrop (with logo shadows) + live logo letters on top ----
  s_menu_panel = lv_image_create(scr);
  lv_image_set_src(s_menu_panel, &img_menu);
  lv_obj_set_pos(s_menu_panel, 0, 0);
  for (int i = 0; i < LOGO_LT_N; i++) {
    s_logo_lt[i] = lv_image_create(s_menu_panel);
    lv_image_set_src(s_logo_lt[i], &img_logo_lt[i]);
    lv_obj_set_pos(s_logo_lt[i], logo_lt_x[i], logo_lt_y[i]);
  }
  for (int i = 0; i < MENU_FRUIT_N; i++) {
    s_menu_fruit[i] = lv_image_create(s_menu_panel);
    lv_image_set_src(s_menu_fruit[i], &img_menu_fruit[i]);
    lv_obj_set_pos(s_menu_fruit[i], menu_fruit_x[i], menu_fruit_y[i]);
  }
  menu_intro();  // boot lands on the menu: play the drop-in right away
  kiss_ykwatch_game(true);  // and the cover watches for the owner's YubiKey

  // ---- game over: baked artwork image + overlaid dynamic numbers ----
  s_over_panel = lv_image_create(scr);
  lv_image_set_src(s_over_panel, &img_gameover);
  lv_obj_set_pos(s_over_panel, 0, 0);
  lv_obj_add_flag(s_over_panel, LV_OBJ_FLAG_HIDDEN);

  s_over_lbl = lv_label_create(s_over_panel);  // big score number (on the card)
  lv_label_set_text(s_over_lbl, "0");
  lv_obj_set_style_text_color(s_over_lbl, lv_color_hex(0xFFFFFF), 0);
  lv_obj_set_style_text_font(s_over_lbl, OVER_NUM_FONT, 0);
  lv_obj_align(s_over_lbl, LV_ALIGN_TOP_MID, 0, OVER_NUM_Y);

  s_best_lbl = lv_label_create(s_over_panel);  // BEST n
  lv_label_set_text(s_best_lbl, "BEST  0");
  lv_obj_set_style_text_color(s_best_lbl, lv_color_hex(0xECC878), 0);
  lv_obj_set_style_text_font(s_best_lbl, &lv_font_montserrat_28, 0);
  lv_obj_align(s_best_lbl, LV_ALIGN_TOP_MID, 0, OVER_BEST_Y);

  s_newbest = lv_image_create(s_over_panel);  // NEW BEST! ribbon (shown when beaten)
  lv_image_set_src(s_newbest, &img_newbest);
  lv_obj_align(s_newbest, LV_ALIGN_TOP_MID, 0, OVER_RIBBON_Y);
  lv_obj_add_flag(s_newbest, LV_OBJ_FLAG_HIDDEN);


  // ---- hidden KISS Signer menu (baked) — revealed only by the "K" unlock gesture ----
  s_home = lv_image_create(scr);
  // img_wallet keeps its name: it is generated into kiss_img.c beside a baked
  // RLE blob, so renaming it means regenerating three thousand lines of asset
  // for a symbol no owner ever sees.
  lv_image_set_src(s_home, &img_wallet);
  lv_obj_set_pos(s_home, 0, 0);
  // THE home-twitch bug: motes travel outside the 480px bounds (park at y=500,
  // exit above the top), which silently makes this container scrollable — LVGL
  // then shifts the ENTIRE page to chase the overflowing children. Same trap
  // the screensaver already guards against ("floating fruit go off-edge").
  lv_obj_clear_flag(s_home, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scrollbar_mode(s_home, LV_SCROLLBAR_MODE_OFF);
  lv_obj_add_flag(s_home, LV_OBJ_FLAG_HIDDEN);

  // Live accent chrome — the baked art carries only a DIM skeleton of these
  // (kiss_mock.py live_frames): card frames + wash, corner brackets, title
  // underline, chip frame, theme tag. kiss_home_restyle() paints them in the
  // active accent, so switching themes recolors the home with zero re-bake.
  //
  // ONE weight for all four tiles. This was a two-tier treatment per HANDOFF-05:
  // SIGN and RECEIVE, the two daily verbs, took a 2px accent border plus the
  // 18px glow, while KEYS and SETTINGS took 1px of WT_EDGE and no glow.
  //
  // On glass that did not read as a hierarchy, it read as a rendering fault --
  // two lit tiles beside two dim ones, on a row of four identically sized boxes
  // doing the same kind of job. A hierarchy needs something to separate the
  // tiers; four tiles in one strip, same size, same spacing, same icon language,
  // gives the eye nothing to attribute the difference to, so it attributes it to
  // a bug. The order they sit in already says which two are the daily verbs.
  //
  // The strips inside the frames are RGB565A8 images and are unaffected: dimming
  // those would mean regenerating the bake, which is the pipeline this whole
  // live-chrome approach exists to avoid.
  for (int i = 0; i < 4; i++) {
    lv_obj_t *c = lv_obj_create(s_home);
    lv_obj_remove_style_all(c);
    lv_obj_set_pos(c, HOME_TILE_X(i), SY(150));
    lv_obj_set_size(c, HOME_TILE_W, SY(183));
    lv_obj_set_style_radius(c, SX(12), 0);
    lv_obj_set_style_border_width(c, 2, 0);
    lv_obj_set_style_bg_opa(c, 26, 0);              // glass wash; icons stay readable
    lv_obj_set_style_shadow_width(c, SX(18), 0);        // the baked art's neon glow, live
    lv_obj_set_style_shadow_opa(c, 70, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_CLICKABLE);
    s_card_frame[i] = c;
  }
  static const struct { int x, y; lv_border_side_t side; } CORN[4] = {
    {SX(24), SY(24), LV_BORDER_SIDE_LEFT | LV_BORDER_SIDE_TOP},
    {SX(744), SY(24), LV_BORDER_SIDE_RIGHT | LV_BORDER_SIDE_TOP},
    {SX(24), SY(424), LV_BORDER_SIDE_LEFT | LV_BORDER_SIDE_BOTTOM},
    {SX(744), SY(424), LV_BORDER_SIDE_RIGHT | LV_BORDER_SIDE_BOTTOM},
  };
  for (int i = 0; i < 4; i++) {
    lv_obj_t *c = lv_obj_create(s_home);
    lv_obj_remove_style_all(c);
    lv_obj_set_pos(c, CORN[i].x, CORN[i].y);
    lv_obj_set_size(c, SX(32), SX(32));
    lv_obj_set_style_border_width(c, 3, 0);
    lv_obj_set_style_border_side(c, CORN[i].side, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_CLICKABLE);
    s_corner[i] = c;
  }
  s_underline = lv_obj_create(s_home);
  lv_obj_remove_style_all(s_underline);
#if KISS_NARROW
  // Two rows under the scaled 62, where the rule sat 2 px below the KISS
  // letters and 3 px above the tagline. kiss_mock.py lifts the word two rows
  // and drops the tagline four, so the rule keeps 6 px from each.
  lv_obj_set_pos(s_underline, SX(46), 64);
#else
  lv_obj_set_pos(s_underline, SX(46), SY(94));
#endif
  lv_obj_set_size(s_underline, SX(143), 3);
  lv_obj_set_style_bg_opa(s_underline, LV_OPA_COVER, 0);
  s_chip_frame = lv_obj_create(s_home);
  lv_obj_remove_style_all(s_chip_frame);
#if KISS_NARROW
  // Wider and a little taller than three fifths of the wide chip: the code
  // inside is set at 23 px here, not scaled down with the box (the bench
  // called the scaled one tiny).
  lv_obj_set_pos(s_chip_frame, HOME_CHIP_X, HOME_CHIP_Y);
  lv_obj_set_size(s_chip_frame, HOME_CHIP_W, HOME_CHIP_H);
#else
  lv_obj_set_pos(s_chip_frame, SX(566), SY(40));
  lv_obj_set_size(s_chip_frame, SX(195), SY(47));
#endif
  lv_obj_set_style_radius(s_chip_frame, SX(10), 0);
  lv_obj_set_style_border_width(s_chip_frame, 2, 0);
  lv_obj_remove_flag(s_chip_frame, LV_OBJ_FLAG_CLICKABLE);
  // live theme tag, bottom-right (replaces the baked dot that always lied MONO)
  //
  // With the LOOP mark after the name. A bare dot and a word read as a status
  // line, and this is a control: a tap steps to the next theme, the Settings
  // swatch's step, on the page where the theme is most visible. The loop is
  // the mark this device already spends on "a tap here advances the value":
  // the network and address type rows in Settings, the 180 degree turn, the
  // unit beside an amount. An outline round the tag was tried first and came
  // off the glass as not obvious. Placed by kiss_home_restyle, because the
  // name is a different width in every theme.
  s_theme_dot = lv_obj_create(s_home);
  lv_obj_remove_style_all(s_theme_dot);
  lv_obj_set_pos(s_theme_dot, SX(676), SY(426));
  lv_obj_set_size(s_theme_dot, SX(16), SX(16));
  lv_obj_set_style_radius(s_theme_dot, SX(8), 0);
  lv_obj_set_style_bg_opa(s_theme_dot, LV_OPA_COVER, 0);
  s_theme_cap = lv_label_create(s_home);
  lv_label_set_text(s_theme_cap, tr(STR_H_THEME));
  lv_obj_set_style_text_color(s_theme_cap, lv_color_hex(0x7A869C), 0);
  lv_obj_set_style_text_font(s_theme_cap, home_small_font(), 0);
  lv_obj_set_pos(s_theme_cap, SX(704), SY(408));
  s_theme_lbl = lv_label_create(s_home);
  lv_obj_set_style_text_font(s_theme_lbl, home_small_font(), 0);
  lv_obj_set_style_text_letter_space(s_theme_lbl, 1, 0);
  lv_obj_set_pos(s_theme_lbl, SX(704), SY(428));
  s_theme_loop = lv_label_create(s_home);
  lv_label_set_text(s_theme_loop, LV_SYMBOL_LOOP);
  lv_obj_set_style_text_font(s_theme_loop, home_small_font(), 0);
  lv_obj_set_style_text_color(s_theme_loop, wt_accent(), 0);

  // Fingerprint chip (top-right) — the baked art leaves this area BLANK (dynamic
  // content); live labels own it. Coords from assets/generators/kiss_mock.py.
  // Step-1 proof: shows the boot-selftest fingerprint of the dev seed.
  s_fp_chip = lv_label_create(s_home);
  lv_label_set_text(s_fp_chip, s_fp_hex);
  lv_obj_set_style_text_color(s_fp_chip, wt_accent(), 0);
#if KISS_NARROW
  lv_obj_set_style_text_font(s_fp_chip, &font_kiss_mono23, 0);  // fills the wider chip
#else
  lv_obj_set_style_text_font(s_fp_chip, wt_font_mono28(), 0);   // fills the chip frame
#endif
  lv_obj_set_style_text_letter_space(s_fp_chip, 2, 0);

  s_fp_cap = lv_label_create(s_home);
  lv_label_set_text(s_fp_cap, tr(STR_H_FINGERPRINT));
  lv_obj_set_style_text_color(s_fp_cap, lv_color_hex(0x7A869C), 0);   // muted, like the mock
  lv_obj_set_style_text_font(s_fp_cap, KISS_NARROW ? wt_font28() : home_small_font(), 0);
  fp_chip_place();

  s_cam_lbl = lv_label_create(s_home);         // bottom-center status/error slot: blank
  lv_label_set_text(s_cam_lbl, "");              // until something (camera/error) fills it.
  lv_obj_set_style_text_color(s_cam_lbl, lv_color_hex(0x7A869C), 0);  // baked art leaves this
  lv_obj_set_style_text_font(s_cam_lbl, wt_font14(), 0);   // bottom gap free
  lv_obj_align(s_cam_lbl, LV_ALIGN_BOTTOM_MID, 0, -SY(14));

  // Persistent storage badge, on the SAME LINE as the build identity and to the
  // right of it. It appears ONLY when these keys live on the SD card, so the
  // home says at a glance that a card is required: accent while the card is in
  // (and breathing, so it reads as live), amber "no card" while it is out.
  // game_tick drives its state and the breathe; hidden for FLASH/AMNESIC, where
  // there is nothing to insert.
  //
  // It sat at (48, 398), stacked directly above the version line, which put two
  // unrelated facts in one corner and left the whole middle of the bottom edge
  // empty. It then sat at a hardcoded 410, on a comment that said the build
  // line "ends around x=380". That is true of a dev build. A RELEASE build
  // prints the commit rather than "dev (local)", which is wider, and this
  // badge came down on the last letter of "encryption: OFF" -- reported off a
  // real board, invisible to every gate, because the sim never builds RELEASE.
  //
  // So it asks. The position is set below, once the build id exists to measure
  // -- the theme cluster does not start until ~710, so a badge of two glyphs
  // has room wherever the version leaves it.
  s_sd_badge = lv_label_create(s_home);
  lv_label_set_text(s_sd_badge, "");
  lv_obj_set_style_text_font(s_sd_badge, wt_font14(), 0);
  lv_obj_add_flag(s_sd_badge, LV_OBJ_FLAG_HIDDEN);
#if KISS_PMIC
  // The battery: a figure the owner reads, so the build line's font23 rather
  // than the SD badge's marks at font14. batt_badge_sync places and shows it.
  s_batt_badge = lv_label_create(s_home);
  lv_label_set_text(s_batt_badge, "");
  lv_obj_set_style_text_font(s_batt_badge, wt_font23(), 0);
  lv_obj_add_flag(s_batt_badge, LV_OBJ_FLAG_HIDDEN);
#endif

  // The test network, top centre between the baked "KISS" logo and the
  // fingerprint. A DOT AND A WORD, not a pill: the lozenge was the only
  // rounded box on a screen whose other status -- "theme (dot) MONO", bottom
  // right -- is already exactly this shape, and the fingerprint beside it
  // wears square brackets. One screen, three shapes for three facts, and the
  // odd one out was the one that mattered most.
  //
  // The DOT keeps the amber and BREATHES; the word takes the theme. Same rule
  // as every status on the device now: the mark carries the caution, the words
  // carry the accent. Shown only off mainnet, so an ordinary signer's home is
  // clean, and kept in sync by kiss_home_refresh().
  s_net_dot = lv_obj_create(s_home);
  lv_obj_remove_style_all(s_net_dot);
  lv_obj_set_size(s_net_dot, SX(8), SX(8));
  lv_obj_set_style_radius(s_net_dot, SX(4), 0);
  lv_obj_set_style_bg_color(s_net_dot, WT_WARN, 0);
  lv_obj_set_style_bg_opa(s_net_dot, LV_OPA_COVER, 0);
  lv_obj_set_style_shadow_color(s_net_dot, WT_WARN, 0);
  lv_obj_set_style_shadow_width(s_net_dot, SX(10), 0);
  lv_obj_set_style_shadow_opa(s_net_dot, 140, 0);
  lv_obj_remove_flag(s_net_dot, LV_OBJ_FLAG_CLICKABLE);
  wt_dot_breathe(s_net_dot, 8, 3, false);
  lv_obj_add_flag(s_net_dot, LV_OBJ_FLAG_HIDDEN);

  s_net_lbl = lv_label_create(s_home);
  lv_label_set_text(s_net_lbl, kiss_net_name());   // rewritten per refresh
  lv_obj_set_style_text_color(s_net_lbl, wt_accent(), 0);
  lv_obj_add_flag(s_net_lbl, WT_FLAG_ACCENT);
  // font23, not 14. The chain the coins are on is the single most consequential
  // fact on this screen and it was set at the size this device reserves for
  // marks -- chip labels, unit suffixes, chevrons. Reported from the bench in
  // one breath with the corner below it.
  lv_obj_set_style_text_font(s_net_lbl, wt_font23(), 0);
  lv_obj_set_style_text_letter_space(s_net_lbl, 3, 0);
  lv_obj_add_flag(s_net_lbl, LV_OBJ_FLAG_HIDDEN);

  // Build identity, bottom-left — the baked art used to carry a permanent
  // CAUTION pill here (a status light that never changed = dead chrome); now
  // this corner tells the truth instead, same line as the Settings footer.
  // ONE line here. Settings stacks because it has to share its bottom edge with
  // a row of buttons; this edge is empty, so the signature runs along it and
  // stays the quiet thing it is meant to be.
  // NO VERSION in this corner. See kiss_build_id_make_at: it is named twice
  // on SETTINGS > DEVICE at a size an owner can read, and here it was font14
  // chrome nobody could act on. What is left is encryption, and only while it
  // is off -- so on a device with nothing to say the corner is empty.
  //
  // 420 rather than 424: font23 is a taller line box than the font14 this
  // corner used to draw, and the band's own top is what it must stay clear of.
#if KISS_NARROW
  // Inside the corner bracket, not under it: scaled, 48 is 28 px and the
  // bracket's box runs 14..33, so the warning mark sat on its foot.
  s_home_build_id = kiss_build_id_make_at(s_home, SX(24) + SX(32) + 10, SY(420),
                                          false, false, false);
#else
  s_home_build_id = kiss_build_id_make_at(s_home, SX(48), SY(420), false, false, false);
#endif
  // Now the row has a measured width, the badge can stand clear of it.
  lv_obj_set_pos(s_sd_badge, kiss_build_id_right() + SX(28), SY(424));
#if KISS_PMIC
  s_batt_x0 = kiss_build_id_right() + SX(28);
#endif

  // NOTHING here says how to reach the other signer.
  //
  // The line that used to sit at y=372 read "a stroke after the word asks for
  // a passphrase". The argument for it was sound as far as it went: routing is
  // uniform, so a word alone opens these keys on every device, and an owner
  // who configured a passphrase and then forgot the stroke would land here and
  // conclude the device lost their coins. The line was shown in every session
  // precisely so its presence could not single anybody out.
  //
  // It is still off. Whoever is holding the device is reading this screen, and
  // a permanent caption naming the second door tells them the exact next thing
  // to demand. "Every device says it" answers the question of which OWNER is
  // hiding something; it does not answer why the screen should teach the
  // question at all. The way in belongs in docs/walkthrough.md and in the
  // wizard that configures it, not standing under the tiles of a signer
  // somebody may have been made to open.

  // Tile labels, live + translated. The 23px title carries the whole action;
  // the former 14px subtitle duplicated it and was unreadable at arm's length.
  for (int i = 0; i < 4; i++) {
    s_tile_ttl[i] = lv_label_create(s_home);
    lv_label_set_text(s_tile_ttl[i], tr(TILE_TTL_STR[i]));
    lv_obj_set_style_text_font(s_tile_ttl[i], tile_font(tr(TILE_TTL_STR[i])), 0);
    lv_obj_set_style_text_color(s_tile_ttl[i], lv_color_hex(0xE8EEF7), 0);
    lv_obj_set_style_text_align(s_tile_ttl[i], LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_tile_ttl[i], HOME_TILE_LW);
    lv_obj_set_pos(s_tile_ttl[i], HOME_TILE_X(i), SY(TILE_LBL_Y + 22));
  }

  kiss_home_restyle();

  // idle motes: small dim dots (started/stopped with the session)
  for (int i = 0; i < N_MOTES; i++) {
    s_mote[i] = lv_obj_create(s_home);
    lv_obj_remove_style_all(s_mote[i]);
    lv_obj_clear_flag(s_mote[i], LV_OBJ_FLAG_CLICKABLE);   // must never eat a tap
    lv_obj_set_size(s_mote[i], SX(4), SX(4));
    lv_obj_set_style_radius(s_mote[i], 2, 0);
    lv_obj_set_style_bg_color(s_mote[i], wt_accent(), 0);
    lv_obj_set_style_bg_opa(s_mote[i], LV_OPA_COVER, 0);
    lv_obj_set_style_opa(s_mote[i], 0, 0);
    lv_obj_set_pos(s_mote[i], 0, SY(474));
    // A mote rises the full height of the screen, so at some tick it is always
    // sitting below WT_CONTENT_BOTTOM -- which is content crossing the line as
    // far as the screen-walk gate can tell, and is nothing at all as far as a
    // reader can tell. Whether it fired came down to how many ticks the walk
    // had spent before it saved the home frame, so the gate reported a real
    // rule against the one object on the screen the rule was never about.
    wt_mark_decor(s_mote[i]);
  }


  // ---- idle screensaver (attract mode): baked sunset backdrop + pulsing prompt ----
  // Floating fruit are created on activation; this just sets up the backdrop + "tap to play".
  s_saver = lv_image_create(scr);
  lv_image_set_src(s_saver, &img_saver);
  lv_obj_set_pos(s_saver, 0, 0);
  lv_obj_clear_flag(s_saver, LV_OBJ_FLAG_SCROLLABLE);  // floating fruit go off-edge; don't let it scroll
  lv_obj_set_scrollbar_mode(s_saver, LV_SCROLLBAR_MODE_OFF);
  lv_obj_add_flag(s_saver, LV_OBJ_FLAG_HIDDEN);

  s_saver_hint = lv_label_create(scr);   // direct child of the screen (shown/hidden with the saver)
  lv_label_set_text(s_saver_hint, "tap to play");
  lv_obj_set_style_text_color(s_saver_hint, lv_color_hex(0xFFF2CD), 0);
  lv_obj_set_style_text_font(s_saver_hint, &lv_font_montserrat_28, 0);
  lv_obj_set_style_bg_color(s_saver_hint, lv_color_hex(0x10131C), 0);
  lv_obj_set_style_bg_opa(s_saver_hint, 110, 0);            // subtle dark backing so it reads on any backdrop
  lv_obj_set_style_pad_hor(s_saver_hint, SX(24), 0);
  lv_obj_set_style_pad_ver(s_saver_hint, SY(11), 0);
  lv_obj_set_style_radius(s_saver_hint, SX(4), 0);   // a bubble is a pill too
  lv_obj_align(s_saver_hint, LV_ALIGN_BOTTOM_MID, 0, -SY(64));
  lv_obj_add_flag(s_saver_hint, LV_OBJ_FLAG_HIDDEN);
  // The pulse starts with the saver and dies with it (saver_hint_pulse /
  // saver_hide). It used to start HERE, once, at REPEAT_INFINITE -- so it ran
  // for the life of the device, setting an opacity on a hidden label 60 times a
  // second and invalidating it every time, behind the signer's screens and
  // behind the game. Nothing showed it, and nothing stopped it.

  lv_timer_create(game_tick, TICK_MS, NULL);
  s_spawn_timer = lv_timer_create(spawn_tick, 800, NULL);
}

#ifndef SIMULATOR
void app_main(void) {
  kiss_board_radio_hold();   // before anything else: smallest window for the C6
  kiss_board_bus_timeout_off();
  kiss_board_log_info();
#ifndef KISS_RELEASE
  {  // step 1 of the signer build order: prove the crypto stack (libwally)
    uint8_t fp[4];
    int rc = kiss_selftest(fp);
    ESP_LOGI(TAG, "crypto selftest: %s (stage %d) fingerprint %02X%02X%02X%02X",
             rc == 0 ? "PASS" : "FAIL", rc, fp[0], fp[1], fp[2], fp[3]);
    if (rc == 0)
      snprintf(s_fp_hex, sizeof(s_fp_hex), "%02X%02X%02X%02X",
               fp[0], fp[1], fp[2], fp[3]);
    else
      snprintf(s_fp_hex, sizeof(s_fp_hex), "FAIL %d", rc);
  }
#else
  kiss_selftest(NULL);   // release: just wally_init; the chip stays blank
#endif
  // Signing determinism, on the chip that will actually sign. The host test
  // suite proves this against a 64-bit secp256k1 field backend; a riscv32
  // device compiles field_10x26 instead, so these bytes have never been
  // checked here. Two signatures, ~ms, every boot including release.
  // A failure here is not only logged: kiss_psbt_sign refuses to sign at
  // all, so a unit whose curve code has drifted cannot produce a signature
  // rather than producing a quietly wrong one.
  //
  // Hoisted out of its block because the rollback decision below needs it. A
  // signer that cannot sign is exactly the image rollback exists to undo, and
  // confirming it anyway made the refusal permanent instead of temporary.
  int src = kiss_sign_selftest();
  ESP_LOGI(TAG, "signing selftest: %s (stage %d)", src == 0 ? "PASS" : "FAIL", src);
  // What every blocking crypto call actually costs on this board, printed at
  // every non release boot. It adds about a second here and it is the only
  // check in the tree that can see a derivation running in software -- no
  // desktop gate compiles the accelerator at all. See kiss_cryptobench.h.
  kiss_cryptobench_run();
  kiss_board_display_start();
  kiss_board_backlight_on();
  kiss_board_touch_start();
  // The controller's only reader, on its own 100 Hz clock. Before build_game,
  // because the first LVGL pass already polls the seam, and the point of it is
  // that the seam stops being polled on the repaint's clock.
  kiss_touch_start();
  // After the display, because switching the entropy source on reconfigures
  // ADC1 and the analog i2c clock, and the panel's LDO comes up through the
  // same analog block. Nothing needs randomness before a screen exists, so
  // this costs nothing and keeps boot order boring.
  kiss_trng_start();
  build_game();
#if KISS_PANEL_SPI
  ESP_LOGI(TAG, "fruit game running (landscape, turned in the panel)");
#elif KISS_PANEL_SWROT
  ESP_LOGI(TAG, "fruit game running (landscape, manual rotated flush)");
#else
  ESP_LOGI(TAG, "fruit game running (landscape, native panel)");
#endif
  // The one symptom of the GT911 not coming up is a device that ignores you;
  // say it instead. s_menu_panel exists as of build_game.
  if (!kiss_board_touch_ok()) kiss_touch_dead_banner(s_menu_panel);

  // Release the slot that was running before an SD update, now that this
  // firmware has proved the parts a bad image would take out: the crypto
  // selftest above, the display, the touch panel and a built screen. Anything
  // that reboots before this line -- a crash, the watchdog, a hand on the
  // power -- hands the device back to the firmware that was working.
  //
  // Here rather than at unlock, on purpose. Waiting for the owner to type a
  // passphrase would silently revert a good update if they set the device down
  // first, and keys that unlock are not the bar: a device that boots and
  // draws is.
  //
  // "Draws" is this line, and it used to be below the confirmation rather than
  // above it. build_game builds an object tree; the pixels reach the panel from
  // rot_flush, inside the handler loop under this comment. So the slot was
  // released having proved everything EXCEPT the one path no gate on this
  // project can reach -- the manual rotated flush, which the simulator does not
  // compile and never runs. An image that panics on its first flush rebooted
  // with rollback already cancelled, straight back into itself.
  lv_refr_now(NULL);
  // And the selftest is a gate now, not a log line. Both of these decide
  // whether the PREVIOUS firmware gets to come back, which is the only thing
  // that can save a unit whose new image cannot draw or cannot sign.
  // Touch is the third gate, beside drawing and signing. touch_start returns
  // silently on a dead GT911 or a dead I2C bus, the screen keeps looking
  // perfect, and a slot confirmed in that state is a signer nobody can ever
  // drive -- with the rollback that would have undone it already cancelled.
  // Init success only, deliberately NOT a touch event: waiting for a finger
  // re-creates the walk-away revert the comment above rules out.
  // Storage is the fourth gate, beside drawing, signing and touch, and it was
  // missing. build_game returns early on a failed kiss_settings_load and paints
  // the safe-mode screen -- no setup, no home, nothing that can reach the keys
  // -- and then this line confirmed the slot anyway, because the condition
  // only asked about signing and touch. So an image that cannot open NVS made
  // itself permanent on the one boot a reboot would have undone it. Nothing
  // about that is theoretical: a partition table or an encryption state that
  // moved is exactly what an update changes, and exactly what the previous
  // firmware still works with.
  if (kiss_fw_confirm_ok(src == 0, kiss_board_touch_ok(), !s_storage_blocked)) {
    kiss_fw_mark_valid();
  } else if (src != 0) {
    ESP_LOGE(TAG, "signing selftest failed (stage %d): leaving this slot on "
                  "trial so a reboot returns the firmware that worked", src);
  } else if (!kiss_board_touch_ok()) {
    ESP_LOGE(TAG, "touch never came up: leaving this slot on trial so a "
                  "reboot returns the firmware that worked");
  } else {
    ESP_LOGE(TAG, "storage would not open: leaving this slot on trial "
                  "so a reboot returns the firmware that worked");
  }

  while (1) {           // single-threaded LVGL loop (we own the display + flush)
    uint32_t next = lv_timer_handler();
    if (next > 20) next = 20;
    vTaskDelay(pdMS_TO_TICKS(next < 4 ? 4 : next));
  }
}
#endif  // !SIMULATOR
