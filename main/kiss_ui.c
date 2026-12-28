// Step 3: the login. Spec: the passphrase keyboard is the most-used screen —
// big-key landscape QWERTY, char-flash-then-mask entry, show/hide toggle, and
// the fingerprint shown HUGE after entry (there is no "wrong passphrase" error
// by design; the fingerprint is how you recognize your wallet).
#include "kiss_ui.h"
#include "src/widgets/buttonmatrix/lv_buttonmatrix_private.h"   // button_areas, for the key bubble
#include "src/core/lv_obj_event_private.h"   // the hit test answer, for the entry line
#include "src/misc/lv_event_private.h"       // an event's filter, for snap_for
#ifndef SIMULATOR
#include "esp_log.h"   // the STOP screens say why on the serial log
#endif

#include <stdio.h>
#include <string.h>

#include "i18n.h"
#include "kiss_backup.h"  // the paper check, remembered past this session
#include "kiss_crypto.h"
#include "kiss_rehearse.h"
#include "kiss_scan.h"    // kiss_scan_open_raw: passphrase-from-QR
#include "kiss_duress_ui.h"  // last setup step: the word that opens this signer
#include "kiss_lastword.h"   // repair words by index, no allocation
#include "kiss_fpfind.h"     // SEARCH BY FINGERPRINT: the wrong word, by the paper's code
#include "kiss_seed.h"
#include "kiss_setup.h"   // optional full post-creation recovery rehearsal
#include "pass_edit.h"      // insert/delete at the caret, tested in sim/test_passedit.c
#include "kiss_info.h"    // kiss_info_fp_card_open: the "?" on the reveal screen
#include "kiss_kef.h"     // an encrypted passphrase QR opens here
#include "kiss_theme.h"
#include "kiss_wipe.h"  // secret wipes survive dead-store elimination

#include "kiss_fw.h"   // the version as shown
#include "main.h"   // radio_is_held
#ifndef SIMULATOR
#endif
#ifndef KISS_COMMIT_STR
#define KISS_COMMIT_STR "local"
#endif

#define BG_COL   WT_BG
#define INK_COL  WT_INK
#define MUT_COL  WT_MUT
#define KEY_COL  WT_KEY
#define KEYP_COL wt_accent_pressed()

#define PASS_MAX 128
#define FLASH_MS 900                       // last char visible this long, then masked

static lv_obj_t *s_login;                  // full-screen passphrase entry
static lv_obj_t *s_fpscr;                  // full-screen fingerprint reveal
static lv_obj_t *s_slipscr;                // ...and its look alike repairs (restore)
static void fp_slips_close(bool forget);
static void fp_slips_forget(void);
// The staging the fingerprint screen was drawn from (kiss_seed_stage_gen).
// A repair page, a pick and TAP TO OPEN all act on the words the screen
// showed, so each checks the staging has not moved since.
static uint32_t s_fp_gen;
static void fp_redraw_restaged(void);
static lv_obj_t *s_errscr;                 // setup-failed STOP (never enters home)
static lv_obj_t *s_wayinscr;               // saved, the old way in not cleared
static lv_obj_t *s_entry;                  // the masked entry label
static lv_obj_t *s_count;                  // "N characters" (catches hidden typos)
static lv_obj_t *s_showbtn_lbl;
static lv_obj_t *s_kflash;                 // key-press flash, child of s_login
static lv_obj_t *s_kb;
static lv_timer_t *s_mask_tmr;
static lv_obj_t *s_pop;                    // key-press bubble ("visual haptics")
static lv_obj_t *s_pop_lbl;
static lv_timer_t *s_pop_tmr;
static lv_obj_t *s_key_kb;                 // the keyboard the bubble serves, or NULL
static bool     s_key_live;                // a finger is down on a typing key
static bool     s_key_caps, s_key_upper;   // holding makes capitals / has made one
static uint32_t s_key_held, s_key_next;    // the key showing / the one under the finger
static uint32_t s_key_t0;                  // since when it has been under it
static char s_pass[PASS_MAX + 1];
static int s_plen;
static int s_caret;                        // insertion point, 0..s_plen (s_plen = at the end)
static void pop_wipe_text(void);           // defined with the key callout, below
static void keys_drop(void);               // the same
static void keys_mark(lv_obj_t *kb);
static void login_teardown(void);          // defined with wipe_and_close, below
static lv_obj_t *s_caret_obj;              // the visible bar, child of s_entry
static bool s_show;                        // show-all toggle
static bool s_flash;                       // last char currently unmasked
static void (*s_unlocked_cb)(void);
static lv_obj_t *s_cap;                    // caption (setup mode repurposes it)
static bool s_setup_mode;                  // first login after the wizard: type twice
static bool s_pass_later;                  // "add a passphrase" from Settings: the
                                           // wizard's staged seed is not involved
static bool s_first_done;                  // first of the two entries captured
// Restoring words the owner already owns. Everything about staging and
// committing the seed is unchanged -- this ONLY turns off the two checks that
// belong to a passphrase being invented.
//
// Type-twice is a safety net against a typo in a secret nobody has ever seen.
// Re-entering an existing passphrase is the opposite problem: the same typo
// made twice passes, and opens a different, valid, EMPTY wallet under a
// fingerprint the owner has never seen either. The check that actually works
// here already runs on the next screen -- the fingerprint, against the one
// their coordinator shows.
//
// The weak-passphrase gate goes for the same reason. It asks the owner to pick
// a stronger one, and a stronger one is a DIFFERENT WALLET. Nagging about a
// passphrase that cannot be changed without abandoning the coins behind it
// teaches the owner to dismiss the warning that matters.
static bool s_restore_mode;
static bool s_weak_ack;                    // weak passphrase needs a second OK
static lv_obj_t *s_meter;                  // WEAK/FAIR/STRONG (setup only)
static lv_obj_t *s_pp_hint;                // length-coaching hint (setup only)
static char s_first[PASS_MAX + 1];
// The same keyboard, borrowed to collect a KEF backup password. Never a
// passphrase: it opens no wallet and derives no session. Create mode gets the
// meter, the weak ack and type-twice (a typo here is a backup nobody can ever
// open); open mode is a single entry checked by the caller, which answers
// with ONE vague failure — a wrong password and a corrupt envelope must read
// the same. These arms run FIRST in kb_cb, the s_backup_verify_pass shape.
static bool s_kef_mode;
// ...borrowed for a PASSPHRASE rather than a backup password. Same
// keyboard, same no-session contract, different noun -- and the noun is
// load bearing: a passphrase opens keys, a backup password opens an
// envelope, and a caption saying the wrong one on a screen where the
// owner is being asked to prove they remember theirs is the whole bug.
static bool s_kef_pass;
// The same keyboard collecting a Satochip card's PIN (kiss_card_ui.c): no
// wallet, nothing derived here, and it opens on the number plane because
// most card PINs are digits. The card counts the tries, not this screen.
static bool s_card_pin;
static bool s_kef_create;
// The keyboard was borrowed by a screen of an OPEN SESSION (kiss_info, the
// backup check from Settings), as opposed to one of setup or restore. Set by
// the kiss_ui_session_* openers; read by kiss_ui_session_close.
static bool s_session_flow;
// The warning SCAN puts up. A screen of its own beside the keyboard, so the
// keyboard's teardown has to know it is there.
static lv_obj_t *s_scan_warn;
static bool s_kef_first_done;
static char s_kef_first[PASS_MAX + 1];
static int (*s_kef_check_cb)(const char *pass, size_t len);
static void (*s_kef_done_cb)(void);
static void (*s_kef_cancel_cb)(void);
// A passphrase QR that arrived encrypted: Krux seals one with its datum
// tool and opens it in its own passphrase scan. While s_pp_kef is set the
// passphrase keyboard is collecting that QR's password instead, the envelope
// waits in s_pp_env, and whatever was typed before the scan waits in
// s_pp_hold so CANCEL gives it back. All three are wiped with the rest.
static bool s_pp_kef;
static uint8_t s_pp_env[KEF_MAX_ENV];
static size_t s_pp_env_len;
static uint8_t s_pp_unarm[KEF_MAX_ENV];    // file scope: off the LVGL stack
static char s_pp_hold[PASS_MAX + 1];
static int s_pp_hold_len;
static const char *s_pp_cap_txt;
static lv_color_t s_pp_cap_col;
static bool s_pp_cap_alert;
static void pp_kef_ok(void);
static void pp_kef_cancel(void);
static uint8_t s_last_fp[4];               // fingerprint of the wallet just unlocked
static uint8_t s_shown_fp[4];              // candidate shown, unpublished until OPEN
static bool s_shown_fp_valid;
static bool s_caps_lock;                   // CAPS plane: stays until tapped off
static bool s_one_shot;                    // UPPER plane: one character, then back
static uint32_t s_shift_t0;                // last shift-key tap, for double tap
static bool s_hold_lock_ok;                // this shift press may lock on hold
#define SHIFT_DBL_MS 400                   // two shift taps within this = CAPS

// Rough passphrase strength in bits: length x log2(character pool). Only a
// guardrail, only shown at CREATION — the normal login never judges (any
// passphrase might be a legitimate other wallet).
static int pass_bits(void) {
  bool lo = false, up = false, di = false, sy = false;
  for (int i = 0; i < s_plen; i++) {
    char c = s_pass[i];
    if (c >= 'a' && c <= 'z') lo = true;
    else if (c >= 'A' && c <= 'Z') up = true;
    else if (c >= '0' && c <= '9') di = true;
    else sy = true;
  }
  int pool = (lo ? 26 : 0) + (up ? 26 : 0) + (di ? 10 : 0) + (sy ? 33 : 0);
  if (!pool) return 0;
  int lb10 = pool >= 89 ? 65 : pool >= 62 ? 60 : pool >= 36 ? 52
           : pool >= 26 ? 47 : 33;             // log2(pool) x10, coarse
  return s_plen * lb10 / 10;
}

static void meter_refresh(void) {
  if (!s_meter) return;
  if ((!s_setup_mode && !s_kef_create) || s_plen == 0 || s_pp_kef) {
    lv_label_set_text(s_meter, "");
    if (s_pp_hint) lv_label_set_text(s_pp_hint, "");
    return;
  }
  int bits = pass_bits();
  if (bits < 40) {
    lv_label_set_text(s_meter, tr(STR_L_WEAK));
    lv_obj_set_style_text_color(s_meter, lv_color_hex(0xFF4D5E), 0);
  } else if (bits < 70) {
    lv_label_set_text(s_meter, tr(STR_L_FAIR));
    lv_obj_set_style_text_color(s_meter, wt_ink_for(WT_WARN), 0);
  } else {
    lv_label_set_text(s_meter, tr(STR_L_STRONG));
    lv_obj_set_style_text_color(s_meter, WT_OK, 0);
  }
  // Coach toward length while weak or fair; length is the best lever, so the
  // hint does not branch. Cleared once strong.
  if (s_pp_hint) lv_label_set_text(s_pp_hint, bits < 70 ? tr(STR_L_PP_HINT) : "");
}

static lv_obj_t *s_pp_intro;   // setup passphrase-intro screen (owns touch too)

bool kiss_ui_active(void) {
  return s_login != NULL || s_fpscr != NULL || s_errscr != NULL || s_pp_intro != NULL ||
         s_wayinscr != NULL;
}

// The login row's secret deadline, suppressed while the RECOVER screen holds
// the staged secret. The hidden login still owns the touch, but its
// 120-second wipe would erase the passphrase the retry keeps in s_pass -- and
// TRY AGAIN would then commit an EMPTY passphrase under the stale fingerprint,
// opening a different wallet than the one the owner watched the fingerprint
// of. The recovery row carries no deadline of its own (the staged seed may be
// the last copy anywhere), so suppressing this row leaves nothing due.
bool kiss_ui_login_deadline_active(void) {
  return kiss_ui_active() && !kiss_ui_recover_active();
}

// ---- keyboard maps (three planes) ----
//
// The shift and symbol keys read the way a phone's do: one chevron for shift,
// "123" into the numbers and symbols, "#+=" for the second symbol plane, "abc"
// back to letters.
//
// NOT the literal "⇧" the design asks for. U+21E7 is outside every range in
// gen_fonts.sh's LAT list, and a codepoint a label references but the font
// lacks does not draw a box, it hard-hangs the LVGL renderer on the device.
// LV_SYMBOL_UP is FontAwesome F077, which is already subset in, so this is the
// same idea drawn with a glyph that exists.
//
// The one place this deliberately does NOT copy a phone: caps LOCK gets the
// padlock rather than a fourth shading of the same chevron. Behind the dots a
// wrong-case passphrase is invisible, and at login there is no error, just a
// different wallet, so the state that STICKS is the one that has to be
// unmistakable. One-shot shift is transient and self correcting; caps lock is
// not.
#define KEY_SHIFT LV_SYMBOL_UP
#define KEY_CAPS  WT_ICON_LOCK
#define KEY_SYM   "123"
#define KEY_SYM2  "#+="
#define KEY_ABC   "abc"
#if KISS_NARROW
// Dead glass, not a key: the 3.5in's thumb row puts one on each side of CANCEL
// (see key_units). Hidden and disabled, so it draws nothing and a press on it
// does nothing, and the label is one no handler below compares against.
#define KEY_GAP   "gap"
// One thumb row for all five planes; only its first key changes.
#define THUMB_ROW(first) first, KEY_GAP, "CANCEL", KEY_GAP, " ", "OK", ""
#else
#define THUMB_ROW(first) first, "CANCEL", " ", "OK", ""
#endif

static const char *MAP_LOWER[] = {
    "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
    "a", "s", "d", "f", "g", "h", "j", "k", "l", "\n",
    KEY_SHIFT, "z", "x", "c", "v", "b", "n", "m", LV_SYMBOL_BACKSPACE, "\n",
    THUMB_ROW(KEY_SYM)};
// Two upper planes, identical keys. One-shot drops back to lowercase after a
// single character; CAPS stays until tapped again. The lower and upper planes
// now share a shift GLYPH, so the difference between them is carried by the
// highlight kb_plane asserts on that key, and by the letters themselves.
static const char *MAP_UPPER[] = {
    "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "\n",
    "A", "S", "D", "F", "G", "H", "J", "K", "L", "\n",
    KEY_SHIFT, "Z", "X", "C", "V", "B", "N", "M", LV_SYMBOL_BACKSPACE, "\n",
    THUMB_ROW(KEY_SYM)};
static const char *MAP_CAPS[] = {
    "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "\n",
    "A", "S", "D", "F", "G", "H", "J", "K", "L", "\n",
    KEY_CAPS, "Z", "X", "C", "V", "B", "N", "M", LV_SYMBOL_BACKSPACE, "\n",
    THUMB_ROW(KEY_SYM)};
// two symbol planes so ALL 32 ASCII punctuation chars are reachable (spec:
// passphrase = printable ASCII; an untypeable char = an unrecoverable wallet).
// This is why the letter planes say "123" and not "123" alone would do: the
// second plane needs its own name, and "#+=" is the name phones give it.
static const char *MAP_SYM[] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
    "!", "@", "#", "$", "%", "&", "(", ")", "?", "\n",
    KEY_SYM2, "-", "_", "=", "+", ".", ",", "/", LV_SYMBOL_BACKSPACE, "\n",
    THUMB_ROW(KEY_ABC)};
static const char *MAP_SYM2[] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
    "\"", "'", ":", ";", "[", "]", "{", "}", "*", "\n",
    KEY_SYM, "<", ">", "\\", "|", "`", "~", "^", LV_SYMBOL_BACKSPACE, "\n",
    THUMB_ROW(KEY_ABC)};

#if KISS_NARROW
// Key widths in units on the 3.5in. The third row gives shift and backspace 3
// units against 2 per letter: at 1 each, #+= fills its key to 4 px of either
// edge.
//
// The thumb row is 123 4, gap 1, CANCEL 6, gap 1, space 8, OK 6 of 26. CANCEL
// throws away what was typed -- in setup, a seed's only passphrase -- and it
// sat one gap from 123 and the space bar, the two keys a thumb reaches for
// most in that row. A gap wide enough to separate it was a gap every letter
// paid for too, so the gaps shrank to 6 px and CANCEL alone has dead glass
// beside it: a hidden, disabled key each side (KEY_GAP), about 30 px from the
// edge of 123 or space to the edge of CANCEL where a press does nothing. The
// ids after 123 move up by the first gap, so CANCEL is 30 and OK 33 here.
#define KB_THUMB_N 6
#define KB_ID_OK   33
static int key_units(uint32_t id) {
  static const uint8_t thumb[KB_THUMB_N] = {4, 1, 6, 1, 8, 6};
  if (id == 19 || id == 27) return 3;
  if (id > 19 && id < 27) return 2;
  if (id >= 28 && id < 28 + KB_THUMB_N) return thumb[id - 28];
  return 1;
}
static bool key_is_gap(uint32_t id) { return id == 29 || id == 31; }
#else
#define KB_ID_OK   31
#endif

// every plane keeps the same 10/9/9/4 button layout, so the
// id-based ctrls (space #30 width, OK #31 accent; on the 3.5in the thumb row's
// widths and gaps, OK #33) hold on all of them; ctrls are re-asserted anyway
// since LVGL may reset them on map change
static void kb_plane(lv_obj_t *kb, const char **map) {
  lv_buttonmatrix_set_map(kb, map);
  // hold-to-repeat ONLY on backspace (id 27 on every plane): a slow press on a
  // character key must never repeat into the masked field (silent-input footgun)
  lv_buttonmatrix_set_button_ctrl_all(kb, LV_BUTTONMATRIX_CTRL_NO_REPEAT);
  lv_buttonmatrix_clear_button_ctrl(kb, 27, LV_BUTTONMATRIX_CTRL_NO_REPEAT);
#if KISS_NARROW
  for (uint32_t id = 19; id < 28 + KB_THUMB_N; id++) {   // see key_units
    lv_buttonmatrix_set_button_width(kb, id, key_units(id));
    if (key_is_gap(id))
      lv_buttonmatrix_set_button_ctrl(kb, id, LV_BUTTONMATRIX_CTRL_HIDDEN |
                                              LV_BUTTONMATRIX_CTRL_DISABLED);
  }
#else
  lv_buttonmatrix_set_button_width(kb, 30, 3);
#endif
  lv_buttonmatrix_set_button_ctrl(kb, KB_ID_OK, LV_BUTTONMATRIX_CTRL_CHECKED);
  // Shift is id 19 (10 + 9 keys before it). Lower and upper share a glyph, so
  // the lit key is the whole difference between "the next letter is a capital"
  // and "it is not". Assert it on every plane swap rather than trusting LVGL to
  // carry per-button ctrl across a set_map.
  if (map == MAP_UPPER || map == MAP_CAPS)
    lv_buttonmatrix_set_button_ctrl(kb, 19, LV_BUTTONMATRIX_CTRL_CHECKED);
  else
    lv_buttonmatrix_clear_button_ctrl(kb, 19, LV_BUTTONMATRIX_CTRL_CHECKED);
  keys_mark(kb);
}

// ---- LVGL pointer indev over the same touch seam the game uses ----
//
// The seam's UI entry point, not the game's, and the split is about what each
// reader wants out of the one cached sample (main/kiss_touch.h). An indev is
// shown a LEVEL every pass and builds its own presses, clicks and gestures out
// of the sequence, so a level is all this one is given. game_tick's entry point
// replays the edges a slow pass slept through, because it classifies taps
// itself; replaying those into an indev would be a click at a coordinate the
// finger had already left -- a phantom key on the passphrase keyboard, from a
// contact that happened on another screen.
//
// A press that lands on nothing goes to the nearest control within SNAP_REACH,
// about 2 mm. A fingertip covers more than that and the panel reports only its
// centre, so without this a tap that looks right on a thin control does nothing.
// It never moves a press off a control it did hit.
#define SNAP_REACH SY(20)

static lv_obj_t *obj_at(lv_point_t p) {
  lv_obj_t *o = lv_indev_search_obj(lv_layer_sys(), &p);
  if (!o) o = lv_indev_search_obj(lv_layer_top(), &p);
  if (!o) o = lv_indev_search_obj(lv_screen_active(), &p);
  return o;
}

// Does pressing this do anything? A page that only listens for swipes and a
// cover that only blocks what is under it do not. Anything built from a widget
// with input of its own (a key pad, a button) counts as it stands.
static bool obj_acts(lv_obj_t *o) {
  if (lv_obj_get_class(o) != &lv_obj_class) return true;
  for (; o; o = lv_obj_get_parent(o)) {
    const uint32_t n = lv_obj_get_event_count(o);
    for (uint32_t i = 0; i < n; i++) {
      const uint32_t c = lv_obj_get_event_dsc(o, i)->filter & ~(uint32_t)LV_EVENT_PREPROCESS;
      if (c == LV_EVENT_ALL || (c >= LV_EVENT_PRESSED && c <= LV_EVENT_RELEASED))
        return true;
    }
    if (!lv_obj_has_flag(o, LV_OBJ_FLAG_EVENT_BUBBLE)) return false;
  }
  return false;
}

static bool obj_inside(lv_obj_t *o, const lv_obj_t *root) {
  for (; o; o = lv_obj_get_parent(o)) if (o == root) return true;
  return false;
}

// How far to move a new press, {0, 0} to leave it where it landed.
static lv_point_t snap_for(lv_point_t p) {
  static const int8_t DIR[16][2] = {   // sixteenths of a turn, times 100
    {0, -100}, {0, 100}, {-100, 0}, {100, 0},
    {-71, -71}, {71, -71}, {-71, 71}, {71, 71},
    {-38, -92}, {38, -92}, {-38, 92}, {38, 92},
    {-92, -38}, {92, -38}, {-92, 38}, {92, 38},
  };
  lv_point_t none = {0, 0};
  lv_obj_t *hit = obj_at(p);
  if (hit && obj_acts(hit)) return none;
  for (int r = 2; r <= SNAP_REACH; r += 2)
    for (int i = 0; i < 16; i++) {
      const lv_point_t d = {r * DIR[i][0] / 100, r * DIR[i][1] / 100};
      const lv_point_t q = {p.x + d.x, p.y + d.y};
      if (q.x < 0 || q.y < 0 || q.x >= SCREEN_W || q.y >= SCREEN_H) continue;
      lv_obj_t *o = obj_at(q);
      if (!o || o == hit || !obj_acts(o)) continue;
      if (lv_obj_has_state(o, LV_STATE_DISABLED)) continue;
      // A cover that blocks what is under it keeps blocking it.
      if (hit && !obj_inside(o, hit)) continue;
      return d;
    }
  return none;
}

static void indev_read(lv_indev_t *indev, lv_indev_data_t *data) {
  (void)indev;
  static bool was_down;
  static lv_point_t off;   // held for the whole press, so a drag stays a drag
  int x = 0, y = 0;
  if (platform_read_touch_ui(&x, &y)) {
    if (!was_down) off = snap_for((lv_point_t){x, y});
    was_down = true;
    data->state = LV_INDEV_STATE_PRESSED;
    data->point.x = LV_CLAMP(0, x + off.x, SCREEN_W - 1);
    data->point.y = LV_CLAMP(0, y + off.y, SCREEN_H - 1);
  } else {
    was_down = false;
    data->state = LV_INDEV_STATE_RELEASED;
  }
}

// File scope, not function scope, so the simulator can drop it again -- see
// kiss_ui_drop_indev_for_test below.
static lv_indev_t *s_indev;

static void ensure_indev(void) {
  if (s_indev) return;
  s_indev = lv_indev_create();
  lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(s_indev, indev_read);
}

#ifdef SIMULATOR
// Test seam, simulator only. This indev is created lazily, and for a long time
// the only creators were the login screen and the setup wizard -- every way
// into the wallet went through one of them, so nobody noticed the dependency.
// Then the decoy started opening the session directly and arrived with no
// indev: the wallet home drew, the game still worked (it reads the touch
// controller itself), and every LVGL sub-screen was deaf. Settings looked
// frozen. It shipped, because the scripted walk always ran a full setup first
// and so was never cold when it opened the decoy.
//
// The walk cannot get cold on its own -- creating a seed requires the wizard,
// which creates the indev -- so it needs a way to put the process back into the
// state a real board is in at power-on. That is all this does.
void kiss_ui_drop_indev_for_test(void) {
  if (!s_indev) return;
  lv_indev_delete(s_indev);
  s_indev = NULL;
}
#endif

// Keyboard geometry, shared by the matrix itself and the
// 3.5in header fit below.
#if KISS_NARROW
// 104..320 on the 3.5in: down to the glass's own edge, and 6 px higher than
// the 110 it started at, which the header can spare -- the counter row ends
// at 100 (see COUNT_Y). Rows are 49 px, from 45.
#define KB_Y 104
#define KB_H 216
// 6 px across, 5 down, 2 of pad. The gaps were 12 across to keep CANCEL clear
// of its neighbours, which cost every letter 6 px of key; CANCEL has its own
// dead glass now (see key_units), so the letters get the width back: 42 px
// keys on the top row, from 37.
#define KB_GAP_X 6
#define KB_GAP_Y 5
#define KB_PAD   2
#else
#define KB_Y SY(158)
#define KB_H SY(316)
#endif

#if KISS_NARROW
// The 3.5in header, above a keyboard that starts at KB_Y (104). Scaled, the
// SCAN and eye pills were 26 px tall and 5 px apart, the entry sat 61..84 and
// the counter row at 88 put its descenders 3 px off the top key row. The
// pills grow to 32 px with 12 px between them, the entry rises to 48, and the
// counter row sits at 82 unless a wrapped entry pushes it down (hdr_fit).
// SCAN is 68 wide because SCANNER and ESCANEA are 59 px at 14 px type; the
// caption lane stops 12 px short of it.
#define PILL_Y  8
#define PILL_H  32
#define SCAN_X  312
#define SCAN_W  68
#define EYE_X   392
#define EYE_W   60
#define ENTRY_Y 48
#define COUNT_Y 82
#endif

// long-passphrase fitting: past ~78 chars show "..." + the tail (the newest
// chars are what the user is checking). Never scroll-animate a masked secret.
//
// The SIZE is the ladder's, not a ternary's. This read `chars > 40 ? font14 :
// font28` -- the 28 to 14 fall with 23 skipped, which is the exact shape
// wt_body_font was written to stop, on the one screen where an owner checks a
// value character by character. The slot is 704x40 and one font23 line is 29,
// so every secret between 41 and about 62 glyphs was dropping two rungs for
// nothing.
static void entry_apply(const char *txt, int chars) {
  (void)chars;
  // Declared: whatever size this lands on, the text is the OWNER'S secret and
  // there is no copy for anybody to cut. wt_body_font_typed already keeps it
  // out of the FIT gate for the same reason.
  wt_tiny_ok(s_entry);
  // _typed: this is the OWNER'S secret, not the product's copy, so the FIT
  // gate is not told when a 90 character passphrase lands on font14. There is
  // nothing here anybody can shorten.
  lv_obj_set_style_text_font(s_entry,
                             wt_body_font_typed(txt ? txt : "", SX(704), SY(40)), 0);
  // SHOW means the user has already decided nobody is looking, so showing only
  // the tail buys nothing and hides the half they are trying to check (and the
  // half they are about to backspace through). Wrap instead: 128 chars of
  // font14 fit two lines of the 704px slot.
  if (s_show) {
    lv_obj_set_width(s_entry, SX(704));
    lv_label_set_long_mode(s_entry, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_entry, txt);
    return;
  }
  lv_label_set_long_mode(s_entry, LV_LABEL_LONG_SCROLL);
  if (chars > 78) {
    const char *p = txt + strlen(txt);
    int keep = 76;
    while (keep && p > txt) {                    // step back whole UTF-8 chars
      p--;
      while (p > txt && ((*p & 0xC0) == 0x80)) p--;
      keep--;
    }
    static char tail[3 * 76 + 8];
    snprintf(tail, sizeof tail, "...%s", p);
    lv_label_set_text(s_entry, tail);
    kiss_wipe(tail, sizeof tail);   // LVGL copied it; the static buffer must not keep it
  } else {
    lv_label_set_text(s_entry, txt);
  }
}

// ---- the caret: tap a character while SHOW is on, edit there ----
// Shown only with SHOW on. Behind the dots there is nothing to aim at, and a
// passphrase edited in the wrong place is one nobody can reproduce.
static void caret_refresh(void) {
  if (!s_caret_obj || !s_entry) return;
  if (!s_show || s_plen == 0) {
    lv_obj_add_flag(s_caret_obj, LV_OBJ_FLAG_HIDDEN);
    return;
  }
  lv_obj_update_layout(s_entry);      // letter_pos reads the settled line breaks
  const lv_font_t *f = lv_obj_get_style_text_font(s_entry, LV_PART_MAIN);
  lv_point_t p;
  lv_label_get_letter_pos(s_entry, (uint32_t)s_caret, &p);
  lv_obj_set_size(s_caret_obj, 2, lv_font_get_line_height(f));
  lv_obj_set_style_bg_color(s_caret_obj, wt_accent(), 0);
  lv_obj_set_pos(s_caret_obj, p.x, p.y);
  lv_obj_clear_flag(s_caret_obj, LV_OBJ_FLAG_HIDDEN);
}

// ---- entry display: dots, optional flash of the newest char, show-all ----
// The label's text lives in LVGL's heap, copied there by lv_label_set_text,
// and while SHOW is on that copy IS the passphrase. Wipe the previous render
// before replacing it, on every re-render; the guard skips the label's
// initial static-empty text, which is not ours to write.
static void entry_wipe_text(void) {
  if (!s_entry) return;
  const char *t = lv_label_get_text(s_entry);
  if (t && *t) kiss_wipe((void *)t, strlen(t) + 1);
}

static void entry_refresh_text(void) {
  static char buf[PASS_MAX * 3 + 8];
  entry_wipe_text();
  meter_refresh();
  if (s_count) {
    int sp = 0;
    for (int i = 0; i < s_plen; i++) if (s_pass[i] == ' ') sp++;
    if (s_plen == 0) lv_label_set_text(s_count, "");
    else if (sp)     // spaces are the classic invisible typo, so call them out
      lv_label_set_text_fmt(s_count, tr(STR_L_COUNT_SP_FMT), s_plen, sp);
    else lv_label_set_text_fmt(s_count, tr(STR_L_COUNT_FMT), s_plen);
  }
  if (s_plen == 0) {
    lv_obj_set_style_text_font(s_entry, wt_font28(), 0);
    // The ghost prompt names what is being typed, and in KEF mode that is a
    // backup password, never a passphrase (vocabulary is load bearing here:
    // a passphrase opens a wallet, this opens an envelope).
    //
    // Where a passphrase is in play the prompt also says it is not one:
    // opening a backup (the passphrase is typed next, and the two get
    // swapped), or making one from keys that have a passphrase. Making one
    // from keys with none keeps the plain prompt; there is nothing to confuse.
    const bool kef_vs_pp = !s_kef_create || !kiss_session_decoy();
    lv_label_set_text(s_entry, tr(s_card_pin ? STR_L_CARD_PIN_PROMPT
                                  : s_pp_kef ? STR_L_KEF_OPEN_PROMPT
                                  : !s_kef_mode || s_kef_pass ? STR_L_TYPE_PROMPT
                                  : kef_vs_pp ? STR_L_KEF_OPEN_PROMPT
                                              : STR_L_KEF_TYPE_PROMPT));
    lv_obj_set_style_text_color(s_entry, MUT_COL, 0);
    kiss_wipe(buf, sizeof buf);
    return;
  }
  lv_obj_set_style_text_color(s_entry, wt_accent(), 0);
  if (s_show) {
    entry_apply(s_pass, s_plen);
    kiss_wipe(buf, sizeof buf);
    return;
  }
  // Dots, with the character just entered left bare for FLASH_MS. That
  // character is the one BEFORE the caret, which is the end of the passphrase
  // in the ordinary case and the middle of it after a tap.
  int n = 0;
  int flash_at = s_flash ? s_caret - 1 : -1;
  for (int i = 0; i < s_plen && n < (int)sizeof(buf) - 4; i++) {
    if (i == flash_at) { buf[n++] = s_pass[i]; continue; }
    buf[n++] = '\xE2'; buf[n++] = '\x80'; buf[n++] = '\xA2';  // U+2022 bullet
  }
  buf[n] = 0;
  entry_apply(buf, s_plen);
  kiss_wipe(buf, sizeof buf);
}

#if KISS_NARROW
// The counter row follows the entry down when a SHOWN passphrase wraps: at a
// fixed 88 the second line of a 90 character passphrase was drawn over
// "characters: 90". If the pushed row would reach the keys, the entry climbs
// instead, no higher than 2 px under the pills.
//
// The length hint sits centred in whatever the counter and the meter leave
// between them, 12 px clear of each. "characters: 9 (spaces: 2)" beside
// "longer is stronger" does not fit 480 px; the hint is coaching and the
// meter beside it already says WEAK, so the hint is the one that stands down.
static void hdr_fit(void) {
  if (!s_entry || !s_count) return;
  lv_obj_set_y(s_entry, ENTRY_Y);
  lv_obj_update_layout(s_entry);
  const int count_h = lv_font_get_line_height(wt_font14());
  int ebot = ENTRY_Y + lv_obj_get_height(s_entry);
  const int over = ebot + 2 + count_h - (KB_Y + KB_PAD);
  if (over > 0) {
    const int ey = LV_MAX(PILL_Y + PILL_H + 2, ENTRY_Y - over);
    lv_obj_set_y(s_entry, ey);
    ebot = ey + lv_obj_get_height(s_entry);
  }
  const int y = LV_MAX(COUNT_Y, ebot + 2);
  lv_obj_set_y(s_count, y);
  if (!s_meter || !s_pp_hint) return;
  lv_obj_update_layout(s_count);
  lv_obj_update_layout(s_meter);
  lv_obj_update_layout(s_pp_hint);
  // The meter ends where the eye pill does, whatever its word's width.
  const int ml = EYE_X + EYE_W - lv_obj_get_width(s_meter);
  lv_obj_set_pos(s_meter, ml, y);
  const char *mt = lv_label_get_text(s_meter);
  const char *ct = lv_label_get_text(s_count);
  const int left = SX(48) + (ct && *ct ? lv_obj_get_width(s_count) + 12 : 0);
  const int right = mt && *mt ? ml - 12 : EYE_X + EYE_W;
  const int hw = lv_obj_get_width(s_pp_hint);
  lv_obj_set_pos(s_pp_hint, left + (right - left - hw) / 2, y);
  if (hw <= right - left) lv_obj_remove_flag(s_pp_hint, LV_OBJ_FLAG_HIDDEN);
  else                    lv_obj_add_flag(s_pp_hint, LV_OBJ_FLAG_HIDDEN);
}
#endif

// Text first, then the caret. The caret is placed by asking the label where a
// character sits, so it can only be positioned once the text it indexes into
// is the text actually on screen.
static void entry_refresh(void) {
  if (s_caret > s_plen || s_caret < 0) s_caret = s_plen;   // never index off the end
  entry_refresh_text();
#if KISS_NARROW
  hdr_fit();
#endif
  caret_refresh();
}

static void mask_cb(lv_timer_t *t) {
  (void)t;
  s_flash = false;
  s_mask_tmr = NULL;
  entry_refresh();
}

static void flash_last(void) {
  s_flash = true;
  if (s_mask_tmr) lv_timer_delete(s_mask_tmr);
  s_mask_tmr = lv_timer_create(mask_cb, FLASH_MS, NULL);
  lv_timer_set_repeat_count(s_mask_tmr, 1);
  entry_refresh();
}

// The caption above the entry carries two unrelated kinds of text. One is a
// quiet eyebrow naming the field ("PASSPHRASE"); the other is the state that
// decides what the owner types next -- "TYPE IT AGAIN TO CONFIRM", "THOSE
// DIDN'T MATCH", "THAT OPENS A DIFFERENT WALLET". Only the eyebrow belongs at
// 14. The rest auto-fit into the 486px left of the SCAN button, wrapping
// rather than running underneath it when a translation is long.
// On the 3.5in the lane stops 12 px short of whatever pill is leftmost: SCAN,
// or the eye when there is no SCAN (a backup password), where TYPE THE EXACT
// BACKUP PASSPHRASE then fits at 18 px instead of dropping to 14.
#if KISS_NARROW
#define CAP_W ((s_kef_mode ? EYE_X : SCAN_X) - 12 - SX(48))
#else
#define CAP_W SX(486)
#endif
// What the caption says now, kept so a refused scan can hand the stage prompt
// back (scan_cap_restore). Every caller passes a tr() string, which lives as
// long as the firmware does.
static const char *s_cap_txt;
static lv_color_t s_cap_col;
static bool s_cap_alert;
static void cap_set(const char *txt, lv_color_t col, bool alert) {
  if (!s_cap) return;
  s_cap_txt = txt;
  s_cap_col = col;
  s_cap_alert = alert;
  lv_label_set_text(s_cap, txt);
  lv_obj_set_style_text_color(s_cap, col, 0);
  // The ladder on EVERY path. This branched on `alert`, which is a colour
  // decision, not a question about whether the string is an eyebrow -- and two
  // of the strings coming through the quiet branch are instructions: "CREATE
  // YOUR PASSPHRASE" and "CREATE A BACKUP PASSWORD", both landing at font14 in
  // a 64px band.
  lv_obj_set_style_text_font(s_cap, wt_body_font(txt, CAP_W, SY(58)), 0);
#if KISS_NARROW
  // Centred on the pills' middle line, measured: a one line caption sat 5 px
  // below the pills' centre and a two line alert ran to 50, onto the entry
  // at 48. Two lines at 14 px now end by 42.
  {
    lv_point_t sz;
    lv_text_get_size(&sz, txt, wt_body_font(txt, CAP_W, SY(58)), 0, 0, CAP_W,
                     LV_TEXT_FLAG_NONE);
    lv_obj_set_pos(s_cap, SX(48), LV_MAX(4, PILL_Y + PILL_H / 2 - sz.y / 2));
  }
  (void)alert;
#else
  lv_obj_set_pos(s_cap, SX(48), alert ? SY(22) : SY(28));
#endif
}

// A refused scan says so in the caption, over whatever prompt was there. The
// next edit or a scan that is used puts that prompt back; anything else that
// sets the caption in between has moved the stage on, and wins.
static const char *s_cap_prev_txt;
static lv_color_t s_cap_prev_col;
static bool s_cap_prev_alert;
static void scan_cap_refuse(void) {
  const char *msg = tr(STR_L_SCAN_REFUSED);
  if (s_cap_txt != msg) {
    s_cap_prev_txt = s_cap_txt;
    s_cap_prev_col = s_cap_col;
    s_cap_prev_alert = s_cap_alert;
  }
  cap_set(msg, WT_STOP, true);
}

static void scan_cap_restore(void) {
  if (s_cap_txt == tr(STR_L_SCAN_REFUSED) && s_cap_prev_txt)
    cap_set(s_cap_prev_txt, s_cap_prev_col, s_cap_prev_alert);
}

// after a weak-ack warning, any edit returns the caption to the stage prompt
static void setup_cap_reset(void) {
  scan_cap_restore();
  if (s_pp_kef) return;     // typing a QR's password, not the passphrase
  if ((!s_setup_mode && !s_kef_create) || !s_weak_ack || !s_cap) return;
  s_weak_ack = false;
  if (s_kef_mode) {
    if (s_kef_first_done)
      cap_set(tr(STR_L_TYPE_AGAIN), wt_ink_for(WT_WARN), true);
    else
      cap_set(tr(STR_L_KEF_PASS_NEW), MUT_COL, false);
    return;
  }
  if (s_first_done) cap_set(tr(STR_L_TYPE_AGAIN), wt_ink_for(WT_WARN), true);
  else              cap_set(tr(STR_L_CREATE_YOUR_PASS), MUT_COL, false);
}

static lv_obj_t *s_cancel_ovl;             // "cancel setup?" confirm (setup mode only)
static lv_obj_t *s_weak_ovl;               // weak-passphrase deliberate-use card
static lv_obj_t *s_warnscr;                // post-setup passphrase warning (one screen)
static bool s_backup_verified;             // every word + exact passphrase rehearsed
static bool s_backup_verify_pass;          // keyboard is checking that passphrase now

// The typed passphrase, cleared through kiss_wipe: an ordinary memset can be
// optimized away the moment the compiler sees the buffer is dead, which is
// exactly the shape every wipe of a secret is in.
static void wipe_login_secrets(void) {
  kiss_wipe(s_pass, sizeof s_pass);
  kiss_wipe(s_first, sizeof s_first);
  kiss_wipe(s_pp_env, sizeof s_pp_env);
  kiss_wipe(s_pp_unarm, sizeof s_pp_unarm);
  kiss_wipe(s_pp_hold, sizeof s_pp_hold);
  s_pp_env_len = 0;
  s_pp_hold_len = 0;
  s_pp_kef = false;
  s_plen = 0;
  s_caret = 0;
}

static void wipe_and_close(void) {
  if (s_wayinscr) { lv_obj_delete_async(s_wayinscr); s_wayinscr = NULL; }
  if (s_cancel_ovl) { lv_obj_delete_async(s_cancel_ovl); s_cancel_ovl = NULL; }
  if (s_weak_ovl) { lv_obj_delete_async(s_weak_ovl); s_weak_ovl = NULL; }
  if (s_warnscr) { lv_obj_delete_async(s_warnscr); s_warnscr = NULL; }
  // cancelling setup before the fingerprint confirm drops the staged seed, so
  // an abandoned setup never leaves a half-made wallet in flash (P0 safety net)
  if (s_setup_mode) kiss_seed_discard();
  wipe_login_secrets();
  s_setup_mode = false;
  s_restore_mode = false;
  s_pass_later = false;
  s_first_done = false;
  s_weak_ack = false;
  s_backup_verified = false;
  s_backup_verify_pass = false;
  s_kef_mode = false;
  s_kef_pass = false;
  s_card_pin = false;
  s_kef_create = false;
  s_session_flow = false;
  if (s_scan_warn) { lv_obj_delete_async(s_scan_warn); s_scan_warn = NULL; }
  s_kef_first_done = false;
  kiss_wipe(s_kef_first, sizeof s_kef_first);
  s_kef_check_cb = NULL;
  s_kef_done_cb = NULL;
  s_kef_cancel_cb = NULL;
  s_plen = 0;
  s_caret = 0;
  s_show = false;
  s_flash = false;
  login_teardown();
}

// A rendered secret is a copy of the passphrase in LVGL's own heap: the entry
// label's current text (the full passphrase while SHOW is on) and the key
// callout's single character. The buffers outlive the wipe of s_pass — they
// are freed only with the screen — so scrub them wherever the login dies
// (login_teardown) or is left standing while the flow moves on (the success
// path of fp_tap_cb).
static void login_scrub_rendered(void) {
  entry_wipe_text();
  pop_wipe_text();
}

// The login screen dies. Scrub every rendered copy of the secret first, kill
// the timers that would call back into freed widgets, then delete the screen
// and null EVERY pointer into it. A half-nulled set leaves the rest dangling
// for the next wipe or callback: recover_screen used to null only s_login,
// and the next teardown then dereferenced the freed entry label.
static void login_teardown(void) {
  login_scrub_rendered();
  if (s_mask_tmr) { lv_timer_delete(s_mask_tmr); s_mask_tmr = NULL; }
  keys_drop();
  s_kb = NULL;
  s_entry = NULL; s_count = NULL; s_showbtn_lbl = NULL; s_cap = NULL;
  s_caret_obj = NULL; s_meter = NULL; s_pp_hint = NULL;
  // async: this runs from event callbacks of children of these screens — deleting
  // an ancestor of the event target mid-event corrupts the rest of the event pass
  if (s_login) { lv_obj_delete_async(s_login); s_login = NULL; }
  if (s_fpscr) { lv_obj_delete_async(s_fpscr); s_fpscr = NULL; }
  fp_slips_close(true);
}

// CANCEL during setup would throw away the seed you just wrote down, so make it
// a deliberate choice instead of a one-tap exit. (Normal login has nothing to
// lose, so it still cancels straight to the game.)
static void cancel_keep_cb(lv_event_t *e) {          // "keep going": dismiss the prompt
  (void)e;
  if (s_cancel_ovl) { lv_obj_delete_async(s_cancel_ovl); s_cancel_ovl = NULL; }
}
static void cancel_discard_cb(lv_event_t *e) {       // "discard": drop the staged seed
  (void)e;
  wipe_and_close();                                  // clears s_cancel_ovl too
}
#if KISS_NARROW
// A two line body at 14 px hung under the title with 60 to 70 px of empty
// card between it and the buttons on the 3.5in. Centred in the band between
// the title and the control below, the same copy reads as the card's middle
// rather than its top; a longer translation fills the band the same way.
static void modal_body_centre(lv_obj_t *card, lv_obj_t *title,
                              lv_obj_t *body, lv_obj_t *below) {
  lv_obj_update_layout(card);
  const int top = lv_obj_get_y(title) + lv_obj_get_height(title);
  const int bot = lv_obj_get_y(below);
  const int y = top + (bot - top - lv_obj_get_height(body)) / 2;
  if (y > lv_obj_get_y(body)) lv_obj_set_y(body, y);
}
#endif

static void recover_screen(void);

static void show_cancel_confirm(void) {
  if (s_cancel_ovl) return;
  // Typing the passphrase again after the keep-the-words screen: the words
  // may already be the wallet, so there is nothing to discard. CANCEL goes
  // back to that screen, where SHOW SEED WORDS and TRY AGAIN still are.
  if (s_setup_mode && kiss_seed_must_keep()) {
    wipe_login_secrets();
    recover_screen();
    return;
  }
  s_cancel_ovl = lv_obj_create(lv_screen_active());
  lv_obj_remove_style_all(s_cancel_ovl);
  lv_obj_set_size(s_cancel_ovl, SCREEN_W, SCREEN_H);
  lv_obj_set_pos(s_cancel_ovl, 0, 0);
  lv_obj_set_style_bg_color(s_cancel_ovl, lv_color_hex(0x000000), 0);
  lv_obj_set_style_bg_opa(s_cancel_ovl, 190, 0);     // dim the keyboard behind
  lv_obj_add_flag(s_cancel_ovl, LV_OBJ_FLAG_CLICKABLE);   // swallow stray taps
  lv_obj_clear_flag(s_cancel_ovl, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_move_foreground(s_cancel_ovl);

  lv_obj_t *card = lv_obj_create(s_cancel_ovl);
  lv_obj_remove_style_all(card);
  // 540x268 only ever fit this body at 14pt: at 23 it needs four lines and the
  // card had 106px between the title and the buttons. Grown so the readable
  // size is the one that fits, not the one that survives.
#if KISS_NARROW
  // 420 wide on the 3.5in, not the scaled 336: KEEP GOING at 18 px with its
  // tracking is 126 px, and the scaled 139 px button left it 6 px of padding
  // a side. The buttons grow to 180 and keep 24 px between them.
  lv_obj_set_size(card, 420, SY(300));
#else
  lv_obj_set_size(card, SX(560), SY(300));
#endif
  lv_obj_center(card);
  lv_obj_set_style_bg_color(card, BG_COL, 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(card, SX(18), 0);
  lv_obj_set_style_border_color(card, lv_color_hex(0xF2B84B), 0);
  lv_obj_set_style_border_width(card, 1, 0);
  lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *t = lv_label_create(card);
  lv_label_set_text(t, tr(STR_L_CANCEL_SETUP_T));
  lv_obj_set_style_text_color(t, INK_COL, 0);
  lv_obj_set_style_text_font(t, wt_font28(), 0);
  lv_obj_align(t, LV_ALIGN_TOP_MID, 0, SY(30));

  // y=82 down to the button row (300 - 22 - 58 = 220) leaves 138px, so 23 fits
  // on four lines. wt_note takes it and drops to 14 only if it cannot.
  // A restore made nothing: its seed words came off the owner's paper or
  // backup. This is also the way out when the restore's SEED WORDS code does
  // not match the paper, so it must not tell that owner they lose a new seed.
  lv_obj_t *s = wt_note(card, tr(s_restore_mode ? STR_L_CANCEL_SETUP_B_RESTORE
                                                : STR_L_CANCEL_SETUP_B),
                        SX(30), SY(82),
                        KISS_NARROW ? 420 - 2 * SX(30) : SX(500), SY(124));
  lv_obj_set_style_text_color(s, MUT_COL, 0);
  lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_CENTER, 0);

  lv_obj_t *keep = lv_button_create(card);           // safe choice, green outline
  lv_obj_set_size(keep, KISS_NARROW ? 180 : SX(232), SY(58));
  lv_obj_align(keep, LV_ALIGN_BOTTOM_LEFT, KISS_NARROW ? 18 : SX(18), -SY(22));
  lv_obj_set_style_bg_color(keep, KEY_COL, 0);
  lv_obj_set_style_border_color(keep, lv_color_hex(0x35D07F), 0);
  lv_obj_set_style_border_width(keep, 2, 0);
  lv_obj_set_style_shadow_width(keep, 0, 0);
  lv_obj_add_event_cb(keep, cancel_keep_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *kl = lv_label_create(keep);
  lv_label_set_text(kl, tr(STR_L_KEEP_GOING));
  lv_obj_set_style_text_color(kl, INK_COL, 0);
  lv_obj_set_style_text_font(kl,
      wt_body_font(tr(STR_L_KEEP_GOING), KISS_NARROW ? 180 - 28 : SX(204), SY(42)), 0);
  lv_obj_set_style_text_letter_space(kl, 2, 0);
  lv_obj_center(kl);

  lv_obj_t *disc = lv_button_create(card);           // destructive choice, red
  lv_obj_set_size(disc, KISS_NARROW ? 180 : SX(232), SY(58));
  lv_obj_align(disc, LV_ALIGN_BOTTOM_RIGHT, KISS_NARROW ? -18 : -SX(18), -SY(22));
  lv_obj_set_style_bg_color(disc, KEY_COL, 0);
  lv_obj_set_style_border_color(disc, lv_color_hex(0xFF4D5E), 0);
  lv_obj_set_style_border_width(disc, 2, 0);
  lv_obj_set_style_shadow_width(disc, 0, 0);
  lv_obj_add_event_cb(disc, cancel_discard_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *dl = lv_label_create(disc);
  lv_label_set_text(dl, tr(STR_L_DISCARD));
  lv_obj_set_style_text_color(dl, lv_color_hex(0xFF4D5E), 0);
  lv_obj_set_style_text_font(dl,
      wt_body_font(tr(STR_L_DISCARD), KISS_NARROW ? 180 - 28 : SX(204), SY(42)), 0);
  lv_obj_set_style_text_letter_space(dl, 2, 0);
  lv_obj_center(dl);
#if KISS_NARROW
  modal_body_centre(card, t, s, keep);
#endif
}

// Capture the first setup entry and move to the exact-repeat stage. Both the
// normal-strength OK path and the weak-passphrase card's explicit USE ANYWAY
// action land here, so the safety-critical transition has one implementation.
static void setup_accept_first(void) {
  memcpy(s_first, s_pass, sizeof s_first);
  s_first_done = true;
  s_weak_ack = false;
  kiss_wipe(s_pass, sizeof s_pass);
  s_plen = 0;
  s_caret = 0;
  s_show = false;
  if (s_showbtn_lbl) lv_label_set_text(s_showbtn_lbl, LV_SYMBOL_EYE_OPEN);
  cap_set(tr(STR_L_TYPE_AGAIN), wt_ink_for(WT_WARN), true);
  entry_refresh();
}

// The KEF twin of setup_accept_first: same transition, its OWN capture
// buffer, so a backup password can never bleed into the setup flow's s_first.
static void kef_accept_first(void) {
  memcpy(s_kef_first, s_pass, sizeof s_kef_first);
  s_kef_first_done = true;
  s_weak_ack = false;
  kiss_wipe(s_pass, sizeof s_pass);
  s_plen = 0;
  s_caret = 0;
  s_show = false;
  if (s_showbtn_lbl) lv_label_set_text(s_showbtn_lbl, LV_SYMBOL_EYE_OPEN);
  cap_set(tr(STR_L_TYPE_AGAIN), wt_ink_for(WT_WARN), true);
  entry_refresh();
}

static void weak_back_cb(lv_event_t *e) {
  (void)e;
  if (s_weak_ovl) { lv_obj_delete_async(s_weak_ovl); s_weak_ovl = NULL; }
  // Keep the entry intact so the owner can lengthen it instead of retyping.
  setup_cap_reset();
}

// A weak passphrase is not a choice the device offers. This card used to say
// so and then put USE ANYWAY under it, selected, at the one moment in the
// product where the owner is most impatient to get past a screen -- so the
// sentence above the pill was advice and the pill was the answer.
//
// It refuses now. Same argument as the dice and the blind draw: this is a
// secret being MADE, and making a longer one costs seconds. The only thing on
// the far side of the warning was a guessable passphrase guarding real funds.
//
// BACK is the whole card, and it keeps the entry, so the way out is to add
// characters to what is already typed rather than start again. What this can
// never become is a judgement at LOGIN: every passphrase there is valid and
// opens some wallet, so a device that refused one would be refusing a wallet
// (see pass_bits). Restoring is exempt for the same reason -- those words and
// that passphrase already exist.
//
// It is not the warning for an EMPTY passphrase either. That is a legitimate
// choice with its own screens, reached by leaving the field empty and pressing
// OK -- the s_plen == 0 arm below, which wipes and goes straight to the
// fingerprint.
static void show_weak_confirm(void) {
  if (s_weak_ovl) return;
  s_weak_ack = true;

  s_weak_ovl = lv_obj_create(lv_screen_active());
  lv_obj_remove_style_all(s_weak_ovl);
  lv_obj_set_size(s_weak_ovl, SCREEN_W, SCREEN_H);
  lv_obj_set_pos(s_weak_ovl, 0, 0);
  lv_obj_set_style_bg_color(s_weak_ovl, lv_color_hex(0x000000), 0);
  lv_obj_set_style_bg_opa(s_weak_ovl, 200, 0);
  lv_obj_add_flag(s_weak_ovl, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_clear_flag(s_weak_ovl, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_move_foreground(s_weak_ovl);

  lv_obj_t *card = lv_obj_create(s_weak_ovl);
  lv_obj_remove_style_all(card);
  // 360, not 440: the body is two lines in English and at most four in the
  // longest translation, and a card sized for text that is not there reads as
  // a missing paragraph. Height here is set by what the copy needs.
  lv_obj_set_size(card, SX(704), SY(360));
  lv_obj_center(card);
  lv_obj_set_style_bg_color(card, BG_COL, 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(card, SX(18), 0);
  lv_obj_set_style_border_color(card, lv_color_hex(0xFF4D5E), 0);
  lv_obj_set_style_border_width(card, 1, 0);
  lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

#if KISS_NARROW
  // 28 px on the 3.5in, and the stack measured from the top of the card: the
  // unscaled 48 px triangle at 20..68 ran 10 px into the title at 58. Icon
  // 14..45, title 50, body 84, BACK at 192 as before.
  lv_obj_t *icon = wt_lbl(card, LV_SYMBOL_WARNING, 0, 0,
                          &lv_font_montserrat_28, lv_color_hex(0xFF4D5E));
  lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 14);
#else
  lv_obj_t *icon = wt_lbl(card, LV_SYMBOL_WARNING, 0, 0,
                          &lv_font_montserrat_48, lv_color_hex(0xFF4D5E));
  lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, SY(30));
#endif

  // A KEF password and a passphrase are different words for a reason: the
  // card must name the thing being weak, and for a backup the threat is
  // unlimited offline guessing rather than "another wallet".
  lv_obj_t *t = wt_lbl(card, tr(s_kef_mode ? STR_L_KEF_WEAK_T : STR_L_WEAK_T),
                       0, 0, wt_font28(), INK_COL);
  lv_obj_set_style_text_letter_space(t, 2, 0);
  lv_obj_align(t, LV_ALIGN_TOP_MID, 0, KISS_NARROW ? 50 : SY(88));

  lv_obj_t *b = wt_note(card, tr(s_kef_mode ? STR_L_KEF_WEAK_ACK
                                            : STR_L_WEAK_ACK),
                        SX(32), KISS_NARROW ? 84 : SY(144), SX(640),
                        KISS_NARROW ? 96 : SY(124));
  lv_obj_set_style_text_color(b, MUT_COL, 0);
  lv_obj_set_style_text_align(b, LV_TEXT_ALIGN_CENTER, 0);

  // One exit, centred on the card's own 704 rather than left where it sat
  // beside the one that is gone. The arrow action sizes to its word, so the
  // centring is an align rather than a measured x.
  lv_obj_t *back = wt_arrow_action(card, tr(STR_C_BACK), true, false,
                                   SX(195), SY(288), SX(314), false, weak_back_cb, NULL);
  lv_obj_align(back, LV_ALIGN_TOP_MID, 0, SY(288));
#if KISS_NARROW
  modal_body_centre(card, t, b, back);
#endif
}

// ---- fingerprint reveal ----
static void setup_fail_screen(const char *why, int rc);
static void recover_screen(void);
// Set by the caller just before setup_fail_screen: a persistent wallet is
// saved and verified, and only the session did not open.
static bool s_fail_saved;
static void fp_tap_cb(lv_event_t *e);

// The commit that could not finish, and the only screen on this device whose
// job is to keep an owner from throwing something away.
//
// It is reached when a KEEP wallet was replacing another and the replacement
// may have taken the old one with it -- the residue scrub erased and could not
// write back, or the new blob committed over the old one and then failed its
// readback. Either way flash holds nothing usable and the staged copy in RAM is
// the last one in existence.
//
// The generic setup STOP used to be shown here, and its body reads "nothing was
// saved. start again from the menu." Every word of that is wrong: something was
// most certainly lost, and starting again is the one action that destroys what
// is left. This screen says the opposite, and gives the two things that are
// actually worth doing -- read the words onto paper, and try the write again.
static lv_obj_t *s_recovscr;
static bool s_recover_retry_queued;
// The same screen for WSEED_ERR_UNVERIFIED: an SD to SD replacement whose new
// file is on the card but did not read back. The words are held for the same
// reason, but the card may already hold them, so it says that instead.
static bool s_recover_card;

static void recover_close(void)
{
    if (s_recovscr) { lv_obj_delete_async(s_recovscr); s_recovscr = NULL; }
}

// The words screen opened from here reads the same staged copy, so the lock
// exemption has to travel with it: s_recovscr is already gone while it is up,
// and without the flag the idle lock's registered kiss_info close would
// delete the one screen naming words that exist nowhere else.
static bool s_words_from_recov;

// The registry row in main.c's SCREENS[] for this state. It owns the touch --
// the game must not read a corner tap or a tile band through the screen --
// and it holds the idle clock off, for the reason the wizard rows give:
// reading twelve words onto paper takes minutes of a screen nobody touches.
// Its close stays NULL there, deliberately. The staged copy in RAM may be the
// last one anywhere, and s_setup_mode surviving is what keeps the type-twice
// login able to commit it; a teardown routed through wipe_and_close would
// call kiss_seed_discard and destroy the wallet it exists to save.
bool kiss_ui_recover_active(void)
{
    return s_recovscr != NULL || s_words_from_recov;
}

// Straight back to the same commit and the same continuation. The passphrase is
// still in s_pass -- fp_tap_cb returns on RECOVER before the wipe below it, so a
// retry derives the identical session and finishes setup exactly as a first
// attempt would have. A scrub or readback that failed once on a transient flash
// error is worth one more press before an owner is sent to their paper.
// Deferred, for the reason the duress and word wizards defer their stages:
// never build a screen inside the event callback that asked for it. Re-entering
// fp_tap_cb synchronously from the pill's own CLICKED handler wedged the walk
// outright -- the retry runs the whole commit and builds the next screen while
// LVGL is still dispatching the press that started it.
static void recover_retry_async(void *ud)
{
    (void)ud;
    s_recover_retry_queued = false;

    // The retry must open the wallet whose fingerprint the owner already saw.
    // Recovery retains s_pass for exactly that, but the screen has its own
    // deadline now (main.c's registry) and an untouched five minutes wipes
    // the passphrase while leaving the words: continuing then would open the
    // empty-passphrase wallet under a stale fingerprint. Never that.
    uint8_t fp[4] = {0};
    bool same = s_shown_fp_valid &&
                kiss_fingerprint(s_plen ? s_pass : NULL, fp) == 0 &&
                memcmp(fp, s_shown_fp, sizeof fp) == 0;
    kiss_wipe(fp, sizeof fp);
    if (!same) {
        // Ask for it again, on the keyboard RECOVER hid rather than deleted.
        // The wipe already put the flow back to its first stage, so the
        // wizard's own type-twice runs from scratch and lands on the same
        // fingerprint screen the commit failed from. Refusing silently was
        // safe and unusable: a button that does nothing, on the screen
        // holding the only copy of a wallet.
        if (!s_login) return;      // nothing to ask with: RECOVER keeps SHOW WORDS
        recover_close();
        lv_obj_remove_flag(s_login, LV_OBJ_FLAG_HIDDEN);
        if (s_entry) { entry_refresh_text(); caret_refresh(); }
        return;
    }

    recover_close();
    fp_tap_cb(NULL);
}

static void recover_retry_cb(lv_event_t *e)
{
    (void)e;
    if (s_recover_retry_queued) return;
    // lv_async_call allocates both a record and a timer. If either allocation
    // fails, leave RECOVER visible: deleting the last-copy screen before the
    // retry is actually queued strands the only safe actions it offers.
    if (lv_async_call(recover_retry_async, NULL) == LV_RESULT_OK)
      s_recover_retry_queued = true;
}

static void recover_words_done(void)
{
    s_words_from_recov = false;
    recover_screen();
}

static void recover_words_cb(lv_event_t *e)
{
    (void)e;
    recover_close();
    s_words_from_recov = true;
    // kiss_seed_load answers from the staging while it is held, so this is the
    // ordinary words screen reading the copy that has not reached flash.
    kiss_info_open_words(lv_screen_active(), recover_words_done, false);
}

#ifndef ESP_PLATFORM
// Opened directly by the walk, like the duress and firmware leaves. Driving it
// through a real failed commit mid-setup wedged the walk: setup does not
// complete, so every tap after it lands on the wrong screen.
void kiss_ui_test_recover_screen(void);
#endif

static void recover_screen(void)
{
#ifdef SIMULATOR
#endif
    // The login is HIDDEN, not deleted. The retry re-derives the same
    // session, and the setup flow after it (the optional rehearsal) reopens
    // the keyboard from the warn screen: setup_warn_words_done un-hides
    // s_login. A deleted login left that step with nothing to type into, and
    // its stale pointers were what the retry's later teardown dereferenced.
    // The rendered copies of the passphrase are scrubbed here (the label
    // heap holds the SHOW text); s_pass itself stays for the retry. The
    // mask timer dies with the scrub: a live flash timer would re-render
    // the retained passphrase into the hidden label on its next tick,
    // repainting the exact text the scrub just erased. s_flash resets so
    // the entry comes back fully masked.
    if (s_login) {
      login_scrub_rendered();
      if (s_mask_tmr) { lv_timer_delete(s_mask_tmr); s_mask_tmr = NULL; }
      s_flash = false;
      lv_obj_add_flag(s_login, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_fpscr) { lv_obj_delete_async(s_fpscr); s_fpscr = NULL; }
    recover_close();

    s_recovscr = wt_screen(lv_screen_active(),
                           tr(s_recover_card ? STR_L_RECOVER_CARD_T
                                             : STR_L_RECOVER_T), NULL);
    // The mono title and its cursor block, like every other page on the
    // system. Three screens in this file were still wearing wt_screen's own
    // sans head and read as a different product beside the page they were
    // reached from.
    wt_chrome_head(s_recovscr);

    // The subject, framed, above the actions: what the device is holding and
    // where it is. WT_ICON_SECRET is the words' own mark everywhere else.
    {
        lv_obj_t *col = lv_obj_create(s_recovscr);
        lv_obj_remove_style_all(col);
        lv_obj_set_pos(col, SX(48), SY(112));
        lv_obj_set_width(col, SX(704));
        lv_obj_set_height(col, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *row = wt_diagram_row(col);
        char b[WT_ICON_TEXT_MAX];
        wt_icon_text(b, sizeof b, WT_ICON_SECRET, tr(STR_D_WORDS));
        wt_chip(row, b, true);
        wt_diagram_op(row, LV_SYMBOL_RIGHT);
        // IN MEMORY: true whether or not the save landed. SD CARD: there,
        // not yet read back.
        wt_chip(row, tr(s_recover_card ? STR_W_SD_BTN : STR_GD_OFF),
                false);
    }
    wt_body_para(s_recovscr, tr(s_recover_card ? STR_L_RECOVER_CARD_B
                                               : STR_L_RECOVER_B), SY(190));

    // SHOW WORDS opens the reveal; TRY AGAIN returns to the login above, so
    // it is the escape and takes the corner, wearing the accent as the way
    // the product steers.
    wt_arrow_action(s_recovscr, tr(STR_I_SHOW_WORDS), false, false, WT_ACT_X,
                    WT_ACTION_Y, SX(300), false, recover_words_cb, NULL);
    wt_arrow_action(s_recovscr, tr(STR_C_TRY_AGAIN), true, true, WT_EXIT_X,
                    WT_ACTION_Y, SX(140), true, recover_retry_cb, NULL);
}
static void setup_warn_screen(void);

// dismiss the STOP screen back to the game; nothing was saved
static void setup_fail_dismiss_cb(lv_event_t *e) {
  (void)e;
  s_caps_lock = false; s_one_shot = false; s_shift_t0 = 0; s_hold_lock_ok = false;
  // Every add-later stop, wherever it failed, returns where the run began
  // (Settings, through its callback), with the session it started from.
  void (*home)(void) = s_pass_later && kiss_session_live() ? s_unlocked_cb : NULL;
  s_setup_mode = false; s_restore_mode = false; s_first_done = false; s_weak_ack = false;
  s_pass_later = false;      // a failed add-later run is over; the next
                             // Settings entry re-arms it
  wipe_login_secrets();
  s_show = false; s_flash = false;
  if (s_errscr) { lv_obj_delete_async(s_errscr); s_errscr = NULL; }
  if (home) home();
}

// Setup couldn't be saved (staged seed failed to commit, or the session didn't
// derive): show a clear STOP instead of silently entering a broken home. The
// screen says STOP and nothing else, on purpose; the serial log names the step
// and its code, because a bare STOP on the bench was the whole report the
// first time the 3.5in board refused a setup.
static void setup_fail_screen(const char *why, int rc) {
#ifndef SIMULATOR
  ESP_LOGE("kiss", "%s: %s failed (rc %d)", s_setup_mode ? "setup" : "login", why, rc);
#endif
  login_teardown();
  // A login that stops here is over: seed words read off a SeedKeeper card
  // for it must not wait for the next unlock.
  if (kiss_seed_temp_open() && !kiss_session_live()) kiss_seed_drop_temp();

  s_errscr = lv_obj_create(lv_screen_active());
  lv_obj_remove_style_all(s_errscr);
  lv_obj_set_size(s_errscr, SCREEN_W, SCREEN_H);
  lv_obj_set_style_bg_color(s_errscr, BG_COL, 0);
  lv_obj_set_style_bg_opa(s_errscr, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_errscr, LV_OBJ_FLAG_CLICKABLE);

  lv_obj_t *icon = lv_label_create(s_errscr);
  lv_label_set_text(icon, LV_SYMBOL_CLOSE);
  lv_obj_set_style_text_color(icon, lv_color_hex(0xFF4D5E), 0);
  lv_obj_set_style_text_font(icon, &lv_font_montserrat_48, 0);
  lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, SY(120));

  // Two setup stops that must not say "nothing was saved": the commit was
  // verified and only the session did not open, or a sealed copy of the
  // words could not be taken back off the card or flash.
  // An add-later run saves nothing: its stop is a failed open.
  const bool setup = s_setup_mode && !s_pass_later;
  const bool saved = setup && s_fail_saved;
  s_fail_saved = false;
  const bool left = setup && rc == WSEED_ERR_ROLLBACK;
  lv_obj_t *t = lv_label_create(s_errscr);
  lv_label_set_text(t, saved ? tr(STR_L_FAIL_SAVED_T)
                     : setup ? tr(STR_L_FAIL_SETUP_T)
                                    : tr(STR_L_FAIL_OPEN_T));
  lv_obj_set_style_text_color(t, INK_COL, 0);
  lv_obj_set_style_text_font(t, wt_font28(), 0);
  lv_obj_align(t, LV_ALIGN_TOP_MID, 0, SY(190));

  lv_obj_t *s = wt_note(s_errscr, saved ? tr(STR_L_FAIL_SAVED_B)
                                : left ? tr(STR_L_FAIL_LEFT_B)
                                : setup ? tr(STR_L_FAIL_SETUP_B)
                                        : tr(STR_L_FAIL_OPEN_B),
                        SX(40), SY(232), SX(720), SY(58));
  lv_obj_set_style_text_color(s, MUT_COL, 0);
  lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_CENTER, 0);

  lv_obj_t *btn = lv_button_create(s_errscr);
  lv_obj_set_size(btn, SX(200), SY(56));
  lv_obj_align(btn, LV_ALIGN_TOP_MID, 0, SY(300));
  lv_obj_set_style_bg_color(btn, KEY_COL, 0);
  lv_obj_set_style_shadow_width(btn, 0, 0);
  lv_obj_add_event_cb(btn, setup_fail_dismiss_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *bl = lv_label_create(btn);
  lv_label_set_text(bl, tr(STR_C_BACK));
  lv_obj_set_style_text_color(bl, INK_COL, 0);
  lv_obj_set_style_text_font(bl, wt_body_font(tr(STR_C_BACK), SX(180), SY(44)), 0);
  lv_obj_center(bl);
}

static void fp_tap_cb(lv_event_t *e) {
  // A tap that reaches a fingerprint screen already retired does nothing.
  // The RECOVER retry calls in with no event and no screen, on purpose.
  if (e && !s_fpscr) return;
  // Nor from a button of a retired one, still waiting to be deleted: the
  // live screen's state would answer for words it did not show.
  if (e && !wt_obj_within(lv_event_get_current_target(e), s_fpscr)) return;
  // Nor while the OTHER CODE list covers it: the owner is still comparing
  // codes, and TAP TO OPEN commits on a plain tap.
  if (e && s_slipscr) return;
  // Nor while SEARCH BY FINGERPRINT covers it.
  if (e && kiss_fpfind_active()) return;
  // Nor for staged words other than the ones this screen showed: the owner
  // sees the fingerprint of what would be saved before saving it.
  if (e && s_setup_mode && kiss_seed_stage_gen() != s_fp_gen) {
    fp_redraw_restaged();
    return;
  }
  void (*cb)(void) = s_unlocked_cb;
  // Fingerprint derivation already proved the staged words + passphrase. Keep
  // the old unlocked session completely untouched until the replacement is
  // durable; otherwise BACK or a failed commit can leave the old home showing
  // while Receive/Sign secretly use the candidate wallet.
  // Three outcomes, not two. "Nonzero is failure, discard the staging" was one
  // rule covering results that mean opposite things.
  //
  //   CLEANUP  the destination is written, read back and byte-compared: this
  //            wallet IS durable and only an old artifact survived. Reporting
  //            it as a failed setup told the owner their wallet did not exist
  //            while it sat on the flash they were about to walk away from.
  //   RECOVER  the partition was erased and the write-back failed. Flash may
  //            hold nothing, so the staged RAM copy is the last one there is
  //            and discarding it IS the data loss, not the report of it.
  //            setup_fail_dismiss_cb does not discard, so it survives the STOP.
  //   others   the previous state is intact and staging is safe to drop.
  // A setup-mode commit publishes the STAGED seed. An add-later run has no
  // staged seed -- the signer's wallet is what it already was; the passphrase
  // derives the session, exactly like an everyday login -- and committing
  // nothing returns WSEED_ERR_NO_SEED, which is not a failure here.
  if (s_setup_mode && !s_pass_later) {
    int crc = kiss_seed_commit();
    if (crc == WSEED_ERR_RECOVER || crc == WSEED_ERR_UNVERIFIED) {
      // Its own screen, not the generic STOP. The staging is kept, and the
      // owner is told to read it onto paper rather than to start again.
      // UNVERIFIED: the new card file is in place and did not read back, so
      // "nothing was saved" would be false too. TRY AGAIN only reads it.
      s_recover_card = crc == WSEED_ERR_UNVERIFIED;
      recover_screen();
      return;
    }
    if (crc != WSEED_OK && crc != WSEED_ERR_CLEANUP) {
#ifndef SIMULATOR
      ESP_LOGE("kiss", "setup: storage mode %d", kiss_seed_mode());
#endif
      kiss_seed_discard();
      wipe_login_secrets();
      setup_fail_screen("seed commit", crc);
      return;
    }
  }
  int orc = kiss_session_open(s_plen ? s_pass : NULL);
  const bool in_ram = kiss_seed_mode() == WSEED_MODE_AMNESIC;
  // A new AMNESIC wallet that will not open: its words are in RAM and
  // nowhere else, and closing the failed session would zero them. They go
  // back to staging and the keep-the-words screen, as after RECOVER, where
  // SHOW SEED WORDS and TRY AGAIN are.
  if (orc != 0 && s_setup_mode && !s_pass_later && in_ram &&
      kiss_seed_keep_active() == 0) {
    kiss_session_close();
    s_recover_card = false;
    recover_screen();
    return;
  }
  if (orc != 0) {
    // A successful setup commit was verified before this second derivation.
    // If the swap still fails, never publish the candidate fingerprint or
    // pretend that an unlocked session exists. An add-later run keeps the
    // session it started from: preparing the new one replaced nothing, and
    // in AMNESIC that session holds the only copy of the seed words.
    if (s_setup_mode && !s_pass_later) kiss_session_close();
    // The typed passphrase dies HERE, not on the failure screen's dismissal:
    // that screen only inherits the login's two-minute secret-idle wipe, so a
    // device set down on it would still sit on plaintext for up to 120 s.
    wipe_login_secrets();
    // Saved means a verified commit of this run; an AMNESIC one is not
    // stored, and an add-later run commits nothing.
    s_fail_saved = s_setup_mode && !s_pass_later && !in_ram;
    setup_fail_screen("session open", orc);
    return;
  }
  if (s_shown_fp_valid) {
    memcpy(s_last_fp, s_shown_fp, sizeof s_last_fp);
  }
  // The passphrase dies HERE, which is what this comment always claimed and
  // what only one of the two branches below actually did. Setup returns to a
  // warning screen first, and every wipe was on the far side of it: OK reached
  // wipe_and_close, VERIFY reached setup_warn_words_done, and an owner who set
  // the device down on that screen reached neither. Setup is also exempt from
  // the idle auto-lock -- deliberately, because writing words down takes
  // minutes -- so the plaintext sat in RAM with nothing coming to clear it.
  //
  // Nothing past this point reads it. The derived session is what Receive and
  // Sign use, and both exits below already wiped exactly this set, so doing it
  // here changes when rather than what. Returning to the keyboard re-types it,
  // which is what setup_warn_words_done was already relying on.
  wipe_login_secrets();
  // The SHOW text is a second copy of the passphrase in the entry label's
  // heap, and the warn screen is on top of a login that stays alive until
  // wipe_and_close: scrub it here, where the buffer dies, not when the screen
  // finally does.
  login_scrub_rendered();
  // The fingerprint screen has done its one job, so it goes now. It used to
  // stay under the warning and under the backup check the warning offers,
  // with TAP TO OPEN live: a tap through the check opened keys a second time,
  // with the passphrase already wiped, and named them with the fingerprint
  // shown for the first. And the two minute wipe, finding it, uncovered the
  // keyboard behind the check.
  if (s_fpscr) { lv_obj_delete_async(s_fpscr); s_fpscr = NULL; }
  if (s_setup_mode) {          // one last screen: what the passphrase really is
    setup_warn_screen();       // (its OK button finishes the unlock)
    return;
  }
  wipe_and_close();
  if (cb) cb();
}

static void fp_back_cb(lv_event_t *e) {
  (void)e;                                   // back to the keyboard, passphrase kept
  if (s_fpscr) { lv_obj_delete_async(s_fpscr); s_fpscr = NULL; }
  if (s_login) lv_obj_clear_flag(s_login, LV_OBJ_FLAG_HIDDEN);
}

// The idle deadline expired with a secret on the glass. Expire the SECRET and
// nothing else: the flow stays where it was, at its entry stage, so the owner
// who walked away comes back to a keyboard asking again -- not to a decision
// half made. Deliberately NOT wipe_and_close: that path discards the staged
// seed under s_setup_mode, and on the commit-failed branch the staging is the
// last copy of the wallet anywhere. This wipes buffers a re-type can replace.
static void pp_kef_leave(void);

void kiss_ui_idle_wipe(void) {
  if (!kiss_ui_active()) return;
  // Seed words read off a SeedKeeper card, waiting for their passphrase:
  // the login is for those words, so it cannot stay at its entry stage
  // without them. Drop them and leave, as CANCEL does.
  if (kiss_seed_temp_open() && !kiss_session_live() && !s_setup_mode) {
    // The passphrase QR scanner, if the owner opened it from this prompt:
    // it sits beside the login and would outlive it.
    if (kiss_scan_active()) kiss_scan_close();
    kiss_seed_drop_temp();
    void (*cb)(void) = s_pass_later ? s_unlocked_cb : NULL;
    wipe_and_close();
    if (cb) cb();
    return;
  }
  // A scanned encrypted passphrase waiting for its QR's password: the caption
  // asks for that password, and the wipe below turns the field back into a
  // passphrase. Left as it was, whoever came back typed the QR's password as
  // a passphrase and opened other keys. The caption goes back first.
  if (s_pp_kef) pp_kef_leave();
  // The fingerprint screen is derived from the passphrase being wiped: TAP TO
  // OPEN there commits with `s_plen ? s_pass : NULL`, so leaving it standing
  // would commit the staged seed under an EMPTY passphrase beneath a stale
  // fingerprint. BACK's own semantics, minus the kept passphrase.
  if (s_fpscr) {
    lv_obj_delete_async(s_fpscr); s_fpscr = NULL;
    if (s_login) lv_obj_clear_flag(s_login, LV_OBJ_FLAG_HIDDEN);
  }
  // The restore's OTHER CODE list sits on that screen: a repair tapped after
  // the wipe would redraw the fingerprint under the empty passphrase. Its
  // repairs go too, so a tap already on its way finds nothing to stage.
  //
  // A SEARCH BY FINGERPRINT search stays, whatever page of it is up. It takes
  // minutes with nobody touching and works on the seed words alone, which
  // are staged and have no deadline in setup; its answer is staged with the
  // owner asked for the passphrase again (fp_find_found). The passphrase
  // still goes on time, here.
  if (kiss_fpfind_active()) { fp_slips_close(false); fp_slips_forget(); }
  else fp_slips_close(true);
  wipe_login_secrets();
  s_first_done = false;      // stage 2 described an entry that no longer exists
  s_show = false;
  s_flash = false;
  // The toggle keeps its own label, and the wipe turns SHOW off underneath
  // it: the button read HIDE over a field that was already masked and empty,
  // so the first press unmasked instead of masking.
  if (s_showbtn_lbl) lv_label_set_text(s_showbtn_lbl, LV_SYMBOL_EYE_OPEN);
  // A weak-passphrase card is a question about the entry just wiped; the
  // cancel confirm is a question about the SETUP and survives on purpose.
  if (s_weak_ovl) { lv_obj_delete_async(s_weak_ovl); s_weak_ovl = NULL; }
  s_weak_ack = false;
  // These flags are the FLOW and stay. The caption walks back to the stage the
  // wipe returned the owner to: a backup rehearsal still asks for the exact
  // backup passphrase, a restore still asks for the existing passphrase, and
  // only a newly made wallet asks the owner to create one.
  if (s_login && s_cap && s_setup_mode) {
    const int cap = s_backup_verify_pass ? STR_L_VERIFY_PASS
                  : s_restore_mode       ? STR_L_PASSPHRASE_CAP
                                         : STR_L_CREATE_YOUR_PASS;
    cap_set(tr(cap), s_backup_verify_pass ? wt_ink_for(WT_WARN) : MUT_COL,
            s_backup_verify_pass);
  }
  if (s_login && s_entry) { entry_refresh_text(); caret_refresh(); }
  pop_wipe_text();   // the key callout may hold the last typed char, hidden or not
}

void kiss_ui_last_fp(uint8_t out[4]) { memcpy(out, s_last_fp, 4); }

bool kiss_ui_live_fp(uint8_t out[4])
{
  uint8_t sfp[4] = {0};
  bool ok = kiss_session_fingerprint(sfp) == 0 && kiss_fp_known(s_last_fp) &&
            memcmp(sfp, s_last_fp, sizeof sfp) == 0;
  if (ok) memcpy(out, sfp, sizeof sfp);
  else    memset(out, 0, sizeof sfp);
  return ok;
}

// "rehearsed during THIS setup", which is the question the setup warning screen
// asks: it is deciding whether to let the owner walk away, so a check done on a
// previous boot is not an answer.
bool kiss_ui_backup_verified(void) { return s_backup_verified; }

// "has this wallet's paper ever been proven against this device", which is the
// question SETTINGS asks. Same fact, longer memory. Kept apart from the flag
// above on purpose -- merging them would let a stored answer excuse the owner
// from the rehearsal they are standing in front of.
bool kiss_ui_backup_checked(void)
{
  return s_backup_verified || kiss_backup_checked(s_last_fp);
}

// The decoy signer opens straight from the game with no login screen at all,
// so nothing here runs to record its fingerprint. main.c sets it directly
// rather than duplicating the home-chip logic on that path.
void kiss_ui_set_last_fp(const uint8_t fp[4])
{
  memcpy(s_last_fp, fp, 4);
}

// Locking must forget WHICH KEYS were open, not only the key material itself.
// s_last_fp is the fingerprint of the keys last unlocked, and it survived
// kiss_session_close: nothing ever cleared it. Two ways that showed:
//
//   * The decoy opens with no login screen, so main.c sets the fingerprint
//     directly from the session it just opened. If that derivation failed it
//     set nothing, and the decoy then rendered the fingerprint of the REAL
//     keys from the previous session -- on the one screen whose whole purpose
//     is that it must not admit those keys exist.
//   * A second derivation can fail after a session opened cleanly, and the
//     fallback was whatever was left here.
//
// Zero is the "no keys open" value; the chip and the backup lookup both key
// off a real fingerprint, so a zeroed one shows nothing rather than the wrong
// thing.
void kiss_ui_forget_fp(void)
{
  kiss_wipe(s_last_fp, sizeof s_last_fp);
}

// Post-setup, pre-home: recovery words + passphrase rederive this wallet.
// Exposed words permit offline passphrase guessing, and nothing can recover a
// lost passphrase. Session is open + seed committed; OK finishes the unlock.
// The owner's word is the LAST thing in setup, and it has to be last: it is
// what opens the passphrase keyboard from the cover, so it only means
// anything once a passphrase exists. Then the wallet opens.
static void (*s_after_duress)(void);

static void duress_done_cb(void) {
  void (*cb)(void) = s_after_duress;
  s_after_duress = NULL;
  if (cb) cb();
}

static void setup_warn_finish(void);

// The commit saved the new wallet but could not forget the one it replaced:
// its word, or the YubiKey asked for with it, may still be stored. Shown once,
// on top of the warning, while the login still owns the touch; OK goes on to
// the rest of setup, the word step included, which writes the new word over
// the old one. s_wayinscr is declared at the top, with the other screens.

static void wayin_left_ok_cb(lv_event_t *e) {
  (void)e;
  if (!s_wayinscr) return;
  lv_obj_delete_async(s_wayinscr);
  s_wayinscr = NULL;
  setup_warn_finish();
}

static void wayin_left_screen(void) {
  s_wayinscr = wt_screen(lv_screen_active(), tr(STR_L_WAYIN_LEFT_T), NULL);
  wt_chrome_head(s_wayinscr);
  wt_body_para_to(s_wayinscr, tr(STR_L_WAYIN_LEFT_B), SY(110), SY(292));
  // Where the cure is, framed the way the way-in notice frames its row.
  char where[96];
  snprintf(where, sizeof where, "%s / %s / %s", tr(STR_G_T),
           tr(STR_I_SEC_NO_UNDO), tr(STR_I_ERASE_BTN));
  wt_value_card(s_wayinscr, tr(STR_L_WAYIN_LEFT_C), where, SX(48), SY(298),
                SX(704), false);
  wt_arrow_action(s_wayinscr, tr(STR_C_OK), true, false, SX(552), WT_ACTION_Y,
                  SX(200), true, wayin_left_ok_cb, NULL);
}

static void setup_warn_ok_cb(lv_event_t *e) {
  (void)e;
  if (s_wayinscr) return;
  // The owed forget runs here, before the word step and never after it: a
  // retry later would erase the word written for the new wallet. Only a run
  // that committed new words can owe one; an add-later run committed nothing.
  if (!s_pass_later && kiss_seed_forget_owed() != 0) {
    wayin_left_screen();
    return;
  }
  setup_warn_finish();
}

static void setup_warn_finish(void) {
  void (*cb)(void) = s_unlocked_cb;
  const bool nopass_setup = kiss_session_decoy();   // see setup_warn_screen
  const bool restored_setup = s_restore_mode;       // wipe_and_close clears it
  const bool later = s_pass_later;                  // ...and this
  wipe_and_close();                        // also deletes s_warnscr
  // A wallet with no passphrase IS the decoy: KISS opens it and there is
  // nothing for a word to open. AMNESIC keeps nothing in flash, a word
  // included, so there the login is the plain keyboard every time.
  if (nopass_setup || kiss_seed_mode() == WSEED_MODE_AMNESIC) {
    if (cb) cb();
    return;
  }
  // The word is written on every run that set a passphrase: without it the
  // cover reaches nothing behind the passphrase. Only a NEW seed is taught
  // the two signers first; someone restoring or adding a passphrase from
  // Settings already has a wallet and goes straight to writing the word.
  s_after_duress = cb;
  kiss_duress_ui_open_setup(lv_screen_active(), !restored_setup && !later,
                            duress_done_cb);
}

static void setup_warn_words_done(void)
{
  if (!kiss_setup_verify_succeeded()) {
    setup_warn_screen();                    // optional check cancelled or did not match
    return;
  }

  // A wallet with NO passphrase has nothing to type, and this asked for it
  // anyway: "TYPE THE EXACT BACKUP PASSPHRASE" on a seed that has none, where
  // the only accepted answer is an empty field and the caption never says so.
  // Every real attempt was rejected, and cancelling left the session's
  // fingerprint zeroed, which is where an owner's 00000000 came from. For
  // these keys the words ARE the whole backup, so matching them finishes the
  // rehearsal. Same flag setup_warn_screen reads below, for the same reason.
  if (kiss_rehearse_after_words(kiss_session_decoy()) == KISS_REHEARSE_VERIFIED) {
    s_backup_verified = true;
    kiss_backup_mark(s_last_fp);
    wipe_login_secrets();
    setup_warn_screen();
    return;
  }

  // The words matched. Now throw away the passphrase that created the session
  // and require it fresh: comparing the resulting fingerprint proves the exact
  // words + exact passphrase combination without ever storing that passphrase.
  s_backup_verify_pass = true;
  wipe_login_secrets();
  s_show = false;
  s_flash = false;
  if (s_showbtn_lbl) lv_label_set_text(s_showbtn_lbl, LV_SYMBOL_EYE_OPEN);
  if (s_fpscr) { lv_obj_delete_async(s_fpscr); s_fpscr = NULL; }
  if (s_login) {
    lv_obj_clear_flag(s_login, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_login);
  }
  cap_set(tr(STR_L_VERIFY_PASS), wt_ink_for(WT_WARN), true);
  entry_refresh();
}

static void setup_warn_verify_cb(lv_event_t *e)
{
  (void)e;
  if (s_warnscr) { lv_obj_delete_async(s_warnscr); s_warnscr = NULL; }
  // This flow runs its own passphrase leg. The check belongs to whoever owns
  // this warning: first setup, or ADD A PASSPHRASE inside an open session,
  // where the lock must take it with the rest.
  kiss_setup_open_verify(lv_screen_active(), setup_warn_words_done,
                         false, s_pass_later);
}

#if KISS_NARROW
// The width a label's text needs on one line, in its own face and tracking.
static int label_ink_w(lv_obj_t *l) {
  lv_point_t sz;
  lv_text_get_size(&sz, lv_label_get_text(l),
                   lv_obj_get_style_text_font(l, LV_PART_MAIN),
                   lv_obj_get_style_text_letter_space(l, LV_PART_MAIN), 0,
                   LV_COORD_MAX, LV_TEXT_FLAG_NONE);
  return sz.x;
}
#endif

static void setup_warn_screen(void) {
  if (s_warnscr) return;
  s_warnscr = lv_obj_create(lv_screen_active());
  lv_obj_remove_style_all(s_warnscr);
  lv_obj_set_size(s_warnscr, SCREEN_W, SCREEN_H);
  lv_obj_set_style_bg_color(s_warnscr, BG_COL, 0);
  lv_obj_set_style_bg_opa(s_warnscr, LV_OPA_COVER, 0);
  lv_obj_add_flag(s_warnscr, LV_OBJ_FLAG_CLICKABLE);   // swallow stray taps
  lv_obj_clear_flag(s_warnscr, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_move_foreground(s_warnscr);

  // Same again: with no passphrase the old copy explained the wrong thing on
  // the screen whose whole job is teaching the owner what they just made.
  //
  // NOT s_plen here. The optional full-backup rehearsal deliberately clears the
  // passphrase and asks for it fresh (setup_warn_words_done), and the compare
  // path zeroes s_plen again the moment it matches -- so by the time this runs
  // after a rehearsal, s_plen is 0 on a wallet that definitely HAS a
  // passphrase. Reading it here told those owners they had none and skipped
  // their stroke setup. The open session knows the truth and cannot drift.
  const bool warn_nopass = kiss_session_decoy();
  const int warn_t = warn_nopass ? STR_L_WARN_T_NOPASS : STR_L_WARN_T;
  const int warn_b = warn_nopass ? STR_L_WARN_B_NOPASS : STR_L_WARN_B;

  lv_obj_t *t = lv_label_create(s_warnscr);
  lv_label_set_text(t, tr(warn_t));
  lv_obj_set_style_text_color(t, wt_ink_for(WT_WARN), 0);
  lv_obj_set_style_text_font(t, wt_font28(), 0);
  lv_obj_align(t, LV_ALIGN_TOP_MID, 0, SY(40));

  // Never print a zeroed fingerprint. Zero is kiss_ui_forget_fp's "no keys
  // open" value and it also survives a derivation that failed, so an owner was
  // shown 00000000 in a value card captioned FINGERPRINT -- a code that looks
  // real, is not, and would be copied onto paper. kiss_setup.c's BACKUP
  // VERIFIED screen already guards this; this screen did not.
  const bool fp_known = kiss_fp_known(s_last_fp);

  // The claims as ruled blocks, not a wall. The no-passphrase branch was the
  // last BARE screen the overlap gate knew: a 740px centred paragraph with
  // nothing framed on the page (its only company is a state chip, which is
  // not a frame). Both bodies were already written in paragraphs, so the
  // blocks split on the blank lines the copy has -- zero new strings in any
  // locale. Lone newlines inside a paragraph were line breaks for the old
  // 740px label; they become spaces so each block wraps to its own width.
  //
  // The trailing "know ... by ... fingerprint:" paragraph is the value card's
  // own intro: it renders as one line above the card and drops with it when
  // no fingerprint derived -- the dangling-colon fault, handled structurally
  // this time instead of by cutting at the last blank line.
  char wb[512];
  snprintf(wb, sizeof wb, "%s", tr(warn_b));
  size_t wlen = strlen(wb);            // before the splits punch NULs into it
  char *para[4] = { wb, NULL, NULL, NULL };
  int np = 1;
  for (char *q = wb; (q = strstr(q, "\n\n")) != NULL && np < 4; ) {
    *q = 0;
    q += 2;
    para[np++] = q;
  }
  for (size_t i = 0; i < wlen; i++)
    if (wb[i] == '\n') wb[i] = ' ';

  const char *fp_intro = np >= 2 ? para[np - 1] : NULL;
  int nclaims = np >= 2 ? np - 1 : np;

  // ROWS, captioned. This was the last why-block pair on the device and the
  // only one drawn with NO heading over either column: two anonymous grey
  // blocks, on the screen that tells an owner what they have just made. A
  // caption says which danger is being read before it is read, and both
  // captions are nouns this screen is already about.
  //
  // The claims are one line each now, which is why the two strings behind
  // them carry newlines that render as spaces. The paragraph SHAPE of these
  // keys is pinned to the twenty translations still holding the old long
  // wording: gen_i18n.py fails a locale whose newline count differs from
  // English, and that check exists because this exact key went stale in
  // twenty locales once already. So the count stays and the words shrink. The
  // lone newlines were the old 740px label's hand wrapping anyway, and the
  // split below has turned them into spaces since the blocks arrived.
  //
  // With a passphrase the second row is the one that keeps it: written down,
  // apart from the seed words, because those words alone restore other keys.
  // Only this branch says it -- keys with no passphrase have nothing to keep.
  //
  // The fingerprint's intro and card hang from where the rows END, not from a
  // fixed line. A translated row that wraps once more used to print straight
  // into "know yours by its fingerprint:" -- in five locales the day the
  // second row arrived. There is room under the card for one more line.
  int intro_y = SY(232), facts_end = 0;
  {
    wt_fact_t facts[2] = {
      { .cap  = tr(warn_nopass ? STR_D_WORDS : STR_L_PASSPHRASE_CAP),
        .val  = para[0],
        .icon = warn_nopass ? WT_ICON_SECRET : WT_ICON_LOCK,
        .icon_col = WT_WARN },
      { .cap  = tr(warn_nopass ? STR_L_PASSPHRASE_CAP : STR_L_WARN_WRITE_C),
        .val  = nclaims >= 2 ? para[1] : NULL,
        .icon = LV_SYMBOL_WARNING, .icon_col = WT_WARN },
    };
    const int fend = wt_facts(s_warnscr, SY(110), facts, nclaims >= 2 ? 2 : 1);
    facts_end = fend;
    intro_y = LV_MAX(intro_y, fend + SY(8));
  }

  lv_obj_t *intro = NULL;
  if (fp_known && fp_intro) {
    lv_obj_t *n = lv_label_create(s_warnscr);
    intro = n;
    lv_label_set_text(n, fp_intro);
    lv_obj_set_style_text_color(n, MUT_COL, 0);
    lv_obj_set_style_text_font(n, wt_font23(), 0);
    lv_obj_align(n, LV_ALIGN_TOP_MID, 0, intro_y);
  }

  // The fingerprint in a value card, and the backup state as a real chip beside
  // it. Both were bare centred labels: on the screen that teaches an owner what
  // they just made, the one figure they have to copy onto paper read as a line
  // of prose rather than as the value the screen is about. The card is what the
  // design review draws around every figure meant to be read off the glass, and
  // it is the same object the Receive and WALLET pages now use, so the three
  // screens present a fingerprint identically.
  //
  // Centred as a pair: the card sizes itself to its caption in whatever locale
  // is rendering, so its x follows the measured width rather than a constant.
#if KISS_NARROW
  // The 3.5in has no height under the card to push into; its card stays put
  // and the intro yields instead (below).
  const int card_y = SY(268);
#else
  const int card_y = intro_y + (SY(268) - SY(232));
#endif
  char fpbuf[16];
  snprintf(fpbuf, sizeof fpbuf, "%02X%02X%02X%02X",
           s_last_fp[0], s_last_fp[1], s_last_fp[2], s_last_fp[3]);
  // Card and chip share a ROW rather than stacking. Stacked, the pair ran from
  // 288 to about 414, and the tall action row starts at 398: the state a holder
  // most needs to see would have been the half under the bar. Side by side the
  // pair is one card tall, which the band from the body's floor to 398 can hold
  // in every locale.
  lv_obj_t *card = fp_known
      ? wt_value_card(s_warnscr, tr(STR_D_FINGERPRINT), fpbuf, SX(110), card_y, SX(300), true)
      : NULL;
  // THREE states, because the flag behind this chip answers one question and
  // the owner in front of it has usually answered another. s_backup_verified
  // is the REHEARSAL: words typed back, passphrase typed back, fingerprint
  // matched. A device that was just RESTORED has not done that rehearsal, and
  // used to be told in red that its full backup was not verified -- at the end
  // of the one flow that had just proved a backup works, by using it. The
  // owner read that as the screen calling them unverified for restoring.
  //
  // So a restore says which copy it proved, in the mark colour rather than the
  // stop colour: something IS proven and something is not. The unproven half
  // is the paper, and VERIFY FULL BACKUP below is exactly the offer to prove
  // it, so the chip does not have to carry the negative as well.
  //
  // A freshly MADE seed keeps the red: nothing has demonstrated a backup of
  // it at all, which is what that colour was always for.
  const int made_by = kiss_seed_source();
  const int restored = !s_backup_verified
                       && (made_by == WSEED_SRC_KEF || made_by == WSEED_SRC_RESTORE
                           || made_by == WSEED_SRC_QR);
  const lv_color_t state_col = s_backup_verified ? WT_OK
                               : restored        ? WT_WARN
                                                 : WT_STOP;
  lv_obj_t *state = wt_state_chip(s_warnscr,
                                  s_backup_verified ? tr(STR_L_BACKUP_VERIFIED)
                                  : made_by == WSEED_SRC_KEF && restored
                                        ? tr(STR_L_BACKUP_KEF_OPENED)
                                  : restored ? tr(STR_L_BACKUP_WORDS_USED)
                                             : tr(STR_L_BACKUP_UNVERIFIED),
                                  state_col);
  lv_obj_update_layout(state);
#if KISS_NARROW
  // The 3.5in has 480 px for a pair the wide board places at fixed 110 and
  // 440: the 180 px card put RESTORED FROM YOUR SEED WORDS at 264..535, off
  // the glass. The card shrinks to its own eight characters, and the pair is
  // centred from both measured widths with 12 px between them. A chip too
  // long for that (VOLLEDIGE BACK-UP NIET GECONTROLEERD) goes under the card
  // instead, and the intro and card climb by the chip's height to make room.
  // Alone, the chip is centred like everything above it.
  if (card) {
    lv_obj_t *cap = lv_obj_get_child(card, 0), *val = lv_obj_get_child(card, 1);
    const int tw = LV_MAX(label_ink_w(cap), label_ink_w(val));
    const int cw = tw + SX(32) + 2 * 12;
    lv_obj_set_width(card, cw);
    lv_obj_set_width(cap, cw - SX(32));
    lv_obj_set_width(val, cw - SX(32));
    lv_obj_update_layout(card);
    const int ch = lv_obj_get_height(card), sw = lv_obj_get_width(state),
              sh = lv_obj_get_height(state);
    if (cw + 12 + sw <= SCREEN_W - 2 * 16) {
      const int x0 = (SCREEN_W - cw - 12 - sw) / 2;
      lv_obj_set_pos(card, x0, card_y);
      lv_obj_set_pos(state, x0 + cw + 12, card_y + (ch - sh) / 2);
    } else {
      const int cy = WT_CONTENT_BOTTOM - 4 - sh - 6 - ch;
      lv_obj_set_pos(card, (SCREEN_W - cw) / 2, cy);
      lv_obj_set_pos(state, (SCREEN_W - sw) / 2, cy + ch + 6);
      if (intro) lv_obj_set_y(intro, cy - (SY(268) - SY(232)));
    }
    // The intro is the one thing here the card already says: it is captioned
    // FINGERPRINT. So where a wrapped row leaves it no room between the rows
    // and the card, it goes rather than printing into either.
    if (intro) {
      lv_obj_update_layout(intro);
      const int iy = lv_obj_get_y(intro), ih = lv_obj_get_height(intro);
      if (iy < facts_end + 2 || iy + ih > lv_obj_get_y(card) - 2) {
        lv_obj_delete(intro);
        intro = NULL;
      }
    }
  } else {
    lv_obj_set_pos(state, (SCREEN_W - lv_obj_get_width(state)) / 2, card_y);
  }
#else
  (void)intro;
  (void)facts_end;   // the wide board pushes the card instead
  if (card) {
    lv_obj_update_layout(card);
    lv_obj_set_pos(state, SX(440),
                   card_y + (lv_obj_get_height(card) - lv_obj_get_height(state)) / 2);
  } else {
    // Alone, the chip takes the card's lane instead of sitting where a card
    // used to be beside it.
    lv_obj_set_pos(state, SX(110), card_y);
  }
#endif

  // I UNDERSTAND's tick answers in green or red for whether skipping is
  // walking past a verified backup or an unchecked one. VERIFY is an ACTION,
  // so it wears the accent: amber is a mark colour, and the state chip beside
  // these two is where the unverified backup is already reported.
  lv_obj_t *verify = wt_word_action(s_warnscr, WT_ICON_ARR_R,
                                    tr(STR_L_VERIFY_FULL_BACKUP), false,
                                    s_backup_verified ? WT_INK : wt_accent(),
                                    !s_backup_verified,
                                    setup_warn_verify_cb, NULL);
  lv_obj_set_pos(verify, SX(48), WT_ACTION_Y_TALL + SY(13));

  // Skipping is allowed, but it must look like a conscious decision.
  lv_obj_t *ok = wt_word_action(s_warnscr, LV_SYMBOL_OK,
                                tr(STR_C_I_UNDERSTAND), true,
                                state_col,
                                false, setup_warn_ok_cb, NULL);
  // The tick alone carries the verdict; the word is a word.
  lv_obj_set_style_text_color(lv_obj_get_child(ok, 1), WT_INK, 0);
  lv_obj_align(ok, LV_ALIGN_TOP_RIGHT, -SX(48), WT_ACTION_Y_TALL + SY(13));
}

#ifdef SIMULATOR
// STATE, not screen. check_screen_coverage proves every screen gets opened; it
// cannot prove every screen gets opened in every STATE, and that gap is exactly
// where the 00000000 fingerprint and the impossible passphrase prompt lived --
// on a screen the walk photographed happily, in the one combination it never
// reached. Both faults were on the no-passphrase branch of a screen whose
// with-passphrase branch had a stop.
//
// So the walk can now ask for the combination directly. Reaching it by walking
// would mean committing a second wallet mid-run and rewriting everything after,
// which is how it stayed unphotographed in the first place.
void kiss_ui_sim_warn_screen(bool verified, bool fp_zero)
{
  if (s_warnscr) { lv_obj_delete_async(s_warnscr); s_warnscr = NULL; }
  s_backup_verified = verified;
  // "fingerprint back" has to actually put one back: the fp_zero call wipes
  // s_last_fp, and nothing on the forced path rederives it, so the verified
  // frame silently rendered the chip-alone layout while its walk comment
  // promised a card. The dev seed's code makes the frame honest.
  if (fp_zero) kiss_wipe(s_last_fp, sizeof s_last_fp);
  else if (!kiss_fp_known(s_last_fp))
    kiss_ui_set_last_fp((const uint8_t[4]){ 0x73, 0xC5, 0xDA, 0x0A });
  setup_warn_screen();
}
#endif

// reveal pop-in: the code card rises + fades in (one-shot, no per-frame cost after)
static void fp_pop_ty_cb(void *v, int32_t y) { lv_obj_set_style_translate_y((lv_obj_t *)v, y, 0); }
static void fp_pop_opa_cb(void *v, int32_t o) { lv_obj_set_style_opa((lv_obj_t *)v, o, 0); }

// The reveal screen's "?": the same explainer the home chip opens, for the
// wallet being revealed. s_shown_fp and not kiss_ui_last_fp, because the
// candidate is deliberately unpublished until the owner taps OPEN, and on the
// very first setup there is no last fingerprint at all.
static void fp_help_cb(lv_event_t *e) {
  (void)e;
  if (!s_fpscr) return;
  char fpbuf[16];
  snprintf(fpbuf, sizeof fpbuf, "%02X%02X%02X%02X",
           s_shown_fp[0], s_shown_fp[1], s_shown_fp[2], s_shown_fp[3]);
  kiss_info_fp_card_open(s_fpscr, s_shown_fp_valid ? fpbuf : NULL, false);
}

// Restoring: look alike repairs of the staged seed words, for when the
// SEED WORDS code is not the one on the paper. See fp_slips_cb.
static kiss_slip_t s_fp_slips[KISS_SLIP_PAGE];   // the page on screen
static int s_fp_nslip;         // how many repairs there are in all
static bool s_fp_typed;        // OTHER CODE is offered: a typed restore
static int s_fp_page;          // which page the list shows
static char s_fp_paper[64];   // the SEED WORDS row as drawn, for the list
static void fp_slips_cb(lv_event_t *e);

static void show_fingerprint(void) {
  uint8_t fp[4] = {0};
  int frc = kiss_fingerprint(s_plen ? s_pass : NULL, fp);
  if (frc != 0) {
    // derivation failed: STOP here. Never cache or reveal the zeroed fp —
    // it would flow into s_last_fp and render as the "SIGNING AS" identity.
    // The typed passphrase dies with it: the fail screen only inherits the
    // login's two-minute secret-idle wipe, and staging is already gone.
    wipe_login_secrets();
    // Re-entry after the keep-the-words screen: the words stay, and so does
    // that screen. Anywhere else the staging is dropped, as before.
    if (s_setup_mode && kiss_seed_must_keep()) {
      recover_screen();
      return;
    }
    if (s_setup_mode) kiss_seed_discard();
    setup_fail_screen("fingerprint derivation", frc);
    return;
  }
  memcpy(s_shown_fp, fp, sizeof s_shown_fp);
  s_shown_fp_valid = true;

  // An EMPTY passphrase is a legitimate choice with its own confirmation card,
  // and the two notes below used to describe a passphrase the owner does not
  // have -- on the first screen the device ever shows them.
  const bool nopass = (s_plen == 0);

  // A real page, at last. This was the one screen on the device built as a bare
  // lv_obj on the active screen: no wt_screen, no card frame, no title, no
  // action bar, two hand rolled pills. Everything it showed was centred in a
  // column down the middle with dead space either side, which is what "the rest
  // looks plain" was pointing at. The big code was never the problem.
  s_fpscr = wt_screen(lv_screen_active(), tr(STR_D_FINGERPRINT), NULL);
  wt_chrome_head(s_fpscr);              // the head every other page wears
  lv_obj_remove_flag(s_fpscr, LV_OBJ_FLAG_CLICKABLE);  // buttons only, no tap-anywhere

  // The "?", top right, same 30px circle and 54px target as every other
  // anonymous help affordance on the device.
  //
  // The notes below say what the code MEANS on this screen; the card behind the
  // "?" is where the equation that produced it lives, and it is the same card
  // the home chip opens. This is the screen where the owner meets the number
  // for the first time, so it is where the question gets asked.
  //
  // The title has to be told to keep clear of the chip. wt_screen fits it to the
  // full 704px lane, and a title has no width of its own, so a long translation
  // of FINGERPRINT would run straight underneath the circle.
  wt_title_fit(s_fpscr, SX(640));
  wt_help_chip(s_fpscr, SX(715), SY(35), MUT_COL, fp_help_cb, NULL);

  // Band one: the code, in a framed card CENTRED at the size it has always had.
  // 420x118 with the number at num48 is what the owner asked to keep, and the
  // brief detour through a full width card is why they had to: something was
  // meant to sit beside it, so the card grew to fill the page when that fell
  // through. Nothing sits beside it. wt_diagram_fp was the candidate and it is
  // a flex ROW of three chips, about 600px in English and wider in half the
  // locales, so a 404 column clipped "RECOVERY WORDS" off one end and
  // "FINGERPRINT" off the other. It stays where it already lives, one tap away
  // behind the FINGERPRINT explainer, and this card goes back to being the one
  // object on its line.
  lv_obj_t *box = lv_obj_create(s_fpscr);
  lv_obj_remove_style_all(box);
  lv_obj_set_pos(box, SX(190), SY(96));
  lv_obj_set_size(box, SX(420), SY(118));
  lv_obj_set_style_radius(box, SX(16), 0);
  lv_obj_set_style_border_width(box, 2, 0);
  lv_obj_set_style_border_color(box, wt_accent(), 0);
  lv_obj_set_style_bg_color(box, lv_color_hex(0x0C1018), 0);
  lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
  lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

  // The caption moves INSIDE the card. Outside it was an eyebrow floating over
  // a box; inside it is the box's own label, which is how every other framed
  // value on this device is built (wt_value_card, the receive address card).
  lv_obj_t *cap = lv_label_create(box);
  lv_label_set_text(cap, tr(STR_L_FP_CAP));
  lv_obj_set_style_text_color(cap, MUT_COL, 0);
  lv_obj_set_style_text_font(cap, wt_font14(), 0);
  lv_obj_set_style_text_letter_space(cap, 2, 0);
  lv_obj_align(cap, LV_ALIGN_TOP_MID, 0, SY(16));
  lv_obj_set_width(cap, SX(384));
  lv_label_set_long_mode(cap, LV_LABEL_LONG_DOT);

  lv_obj_t *big = lv_label_create(box);
  lv_label_set_text_fmt(big, "%02X%02X%02X%02X", fp[0], fp[1], fp[2], fp[3]);
  lv_obj_set_style_text_color(big, wt_accent(), 0);
  // font_kiss_num48, not lv_font_montserrat_48. This is the number the holder
  // copies onto paper next to their recovery words and compares against the
  // home screen forever after, so it is the one value on the device that most
  // needs to render identically every single time. The built-in Montserrat
  // face is proportional, so 8s and 1s changed the string's width with its
  // content. lv_font_montserrat_48 stays in the image regardless: six other
  // sites use it for LV_SYMBOL glyphs and overlay text, so this buys a stable
  // width here and nothing in flash.
  //
  // letter_space 4 goes with it. It was opening up a proportional face to make
  // a hex string scannable; a fixed advance already does that, and the extra
  // tracking on top pushed the 8 characters wider than the box.
  lv_obj_set_style_text_font(big, wt_font_num48(), 0);
  // The code hangs SY(18) off the box's bottom, as it always has, UNLESS the
  // box has more room under the caption than the design had. The box scales
  // with the canvas and the type steps by rungs, so on the 5in (box 1.5
  // times, digits 1.25) the free space under the caption came to 83 px and a
  // fixed bottom margin left 56 of it above the code and 27 below: off
  // centre, reported from the glass. Two fifths of the free space under the
  // code is the 4.3in's own split (18 of 45), so there, on the 7in and on the
  // 3.5in this is the margin it always was, to the pixel.
  lv_obj_update_layout(box);
  const int fp_free = lv_obj_get_content_height(box)
                    - (lv_obj_get_y(cap) + lv_obj_get_height(cap))
                    - lv_obj_get_height(big);
  lv_obj_align(big, LV_ALIGN_BOTTOM_MID, 0, -LV_MAX(SY(18), fp_free * 2 / 5));

  // the code card rises + fades in when the fingerprint is computed
  lv_anim_t pa;
  lv_anim_init(&pa);
  lv_anim_set_var(&pa, box);
  lv_anim_set_duration(&pa, WT_MOTION_MS(260));   // half on the 3.5in's SPI panel
  lv_anim_set_delay(&pa, WT_MOTION_MS(40));
  lv_anim_set_path_cb(&pa, lv_anim_path_ease_out);
  lv_anim_set_exec_cb(&pa, fp_pop_ty_cb);
  lv_anim_set_values(&pa, SY(22), 0);
  lv_anim_start(&pa);
  lv_anim_set_exec_cb(&pa, fp_pop_opa_cb);
  lv_anim_set_values(&pa, 40, 255);
  lv_anim_start(&pa);

  // Band two: the two things an owner has to know about the code above, as the
  // review's pair of ruled blocks. They were centred grey paragraphs stacked
  // down the middle of the page, which is the arrangement people skip; two
  // claims side by side with a coloured rule are two claims somebody reads.
  //
  // Accent on the first because it states how the wallet works, WT_WARN on the
  // second because it is the branch where something has gone wrong: a code that
  // does not match the paper means the passphrase was mistyped, and every
  // passphrase is valid, so nothing else on the device will ever say so.
  //
  // One font for the pair, measured against the longer of the two. Sized apart
  // they land on different rungs and the block that matters more is whichever
  // happened to be shorter.
  {
    // 232: the code box ends at 214 and there is nothing to reclaim above.
    //
    // Two ROWS, and they finally have captions. The pair here was the one
    // place on the device that drew wt_why_block with a NULL head -- two
    // unlabelled grey columns, which is the arrangement people skip, on the
    // screen that shows an owner the name of their keys for the first time.
    // A caption says which of the two an owner is reading before they read
    // it, and the second one is the branch where something has gone wrong:
    // every passphrase is valid, so a code that does not match the paper is
    // the ONLY signal a typo ever gets.
    wt_fact_t facts[3] = {
      { .cap = tr(nopass ? STR_L_NO_PASSPHRASE : STR_D_PASSPHRASE),
        .val = tr(nopass ? STR_L_FP_NOTE_NOPASS : STR_L_FP_NOTE),
        .icon = nopass ? WT_ICON_KEY : WT_ICON_LOCK },
      { .cap = tr(nopass ? STR_L_PASSPHRASE_CAP : STR_W_VBAD_T),
        .val = tr(nopass ? STR_L_FP_NOTE2_NOPASS : STR_L_FP_NOTE2),
        .icon = LV_SYMBOL_WARNING, .icon_col = WT_WARN },
    };
    int nf = 2;
    // SEED WORDS, in setup only: the fingerprint of the seed words alone goes
    // on the paper under them. A seed word miswritten as another list
    // word passes the checksum 1 time in 16 on 12 words and restores other
    // keys with no error; this code is what catches it. Writing it changes
    // nothing for whoever finds the paper, who can derive it from the words.
    //
    // Making the seed it says write; restoring one it says what the paper
    // should read, so a slip in the copy shows here, before any bitcoin moves.
    // With a passphrase it is a second derivation and a second code, the
    // decoy's: the code in the box above belongs with the passphrase, kept
    // away from the seed words, and never on this paper.
    char paper[64];
    s_fp_paper[0] = 0;
    if (s_setup_mode) {
      uint8_t sfp[4] = {0};
      const bool have = nopass ? (memcpy(sfp, fp, 4), true)
                               : kiss_fingerprint(NULL, sfp) == 0;
      if (have && kiss_fp_known(sfp)) {
        // Without a passphrase it is the code in the box itself. "write it"
        // there, because "write this code under them" took two lines.
        char code[24];
        if (nopass)
          snprintf(code, sizeof code, "%s", tr(STR_L_FP_THIS_CODE));
        else
          snprintf(code, sizeof code, "%02X%02X%02X%02X",
                   sfp[0], sfp[1], sfp[2], sfp[3]);
        if (nopass && !s_restore_mode)
          snprintf(paper, sizeof paper, "%s", tr(STR_L_FP_PAPER_NEW_NOPASS));
        else
          snprintf(paper, sizeof paper,
                   tr(s_restore_mode ? STR_L_FP_PAPER_OLD_FMT
                                     : STR_L_FP_PAPER_NEW_FMT), code);
        facts[nf++] = (wt_fact_t){ .cap = tr(STR_L_FP_PAPER_CAP),
                                   .val = paper, .icon = LV_SYMBOL_EDIT };
        // The repair list covers the card, so "this fingerprint" would point
        // at nothing there: it always gets the digits.
        if (nopass && s_restore_mode) {
          char dig[12];
          snprintf(dig, sizeof dig, "%02X%02X%02X%02X", sfp[0], sfp[1], sfp[2], sfp[3]);
          snprintf(s_fp_paper, sizeof s_fp_paper, tr(STR_L_FP_PAPER_OLD_FMT), dig);
        } else {
          snprintf(s_fp_paper, sizeof s_fp_paper, "%s", paper);
        }
      }
      kiss_wipe(sfp, sizeof sfp);
    }
    wt_facts(s_fpscr, SY(232), facts, nf);
  }

  // Restoring, a paper whose code is not the SEED WORDS one has a slip the
  // checksum let through (1 time in 16). OTHER CODE lists the look alike
  // repairs that keep the checksum, each with its code (there is one for
  // about 43% of 12 word seeds), and SEARCH BY FINGERPRINT searches every other one
  // wrong seed word or swapped pair for the code on the paper.
  //
  // Typed restores only. Words out of an encrypted backup are not a copy in
  // somebody's hand, and an edited set would still be called the backup's.
  // Asked of the staging itself (kiss_seed_staged_typed), not the stored
  // source tag: that is a write which can fail and leave an older
  // restore's tag behind, and the flag dies with the staged words.
  fp_slips_close(true);
  s_fp_gen = kiss_seed_stage_gen();
  s_fp_typed = s_setup_mode && s_restore_mode && kiss_seed_staged_typed();
  if (s_fp_typed) {
    char m[WSEED_MAX_MNEMONIC];
    if (kiss_seed_load(m, sizeof m) == 0) {
      int n = kiss_seed_slips(m, NULL, 0);      // how many; pages fill later
      s_fp_nslip = n < 0 ? 0 : n;
    }
    kiss_wipe(m, sizeof m);
  }

  // The action bar every other screen has. This one holds the screen's real
  // action, so it is the second case in WT_BACK_X's rule: the way out goes
  // corner, and TAP TO OPEN takes the left. TAP TO OPEN commits the staged
  // seed on a PLAIN TAP, with no hold and no confirm in front of it, so the
  // corner is exactly where it must not be.
  wt_arrow_action(s_fpscr, tr(STR_C_BACK), true, false, WT_BACK_X,
                  WT_ACTION_Y, SX(140), true, fp_back_cb, NULL);
  wt_arrow_action(s_fpscr, tr(STR_L_TAP_TO_OPEN), false, true, WT_ACT_X,
                  WT_ACTION_Y, SX(260), false, fp_tap_cb, NULL);
  // Between the two, never in TAP TO OPEN's corner: that one commits.
  if (s_fp_typed)
    wt_arrow_action(s_fpscr, tr(STR_L_FP_SLIP_ACT), false, false, SX(330),
                    WT_ACTION_Y, SX(250), false, fp_slips_cb, NULL);

  lv_obj_add_flag(s_login, LV_OBJ_FLAG_HIDDEN);
}

static int fp_slips_on_page(void) {
  return kiss_slip_on_page(s_fp_nslip, s_fp_page);
}

// Fill s_fp_slips with page `page` of the staged words' repairs, searching
// again from its first, so every repair is in reach however many there are.
static bool fp_slips_fill(int page) {
  char m[WSEED_MAX_MNEMONIC];
  kiss_wipe(s_fp_slips, sizeof s_fp_slips);
  s_fp_page = page;
  int n = kiss_seed_load(m, sizeof m) == 0
        ? kiss_seed_slips_from(m, kiss_slip_skip(s_fp_nslip, page), s_fp_slips,
                               KISS_SLIP_PAGE)
        : -1;
  kiss_wipe(m, sizeof m);
  if (n != s_fp_nslip || kiss_seed_stage_gen() != s_fp_gen) {
    kiss_wipe(s_fp_slips, sizeof s_fp_slips);   // the staged words moved
    return false;
  }
  return true;
}

// The staged seed words with repair k put in. False if anything is off.
static bool fp_slip_words(int k, char *out, size_t cap) {
  char w[WSEED_MAX_MNEMONIC];
  const char *rep = k >= 0 && k < fp_slips_on_page()
                    ? kiss_lastword_word(s_fp_slips[k].word) : NULL;
  bool ok = rep && kiss_seed_load(w, sizeof w) == 0;
  size_t o = 0;
  int i = 0;
  if (ok) {
    for (const char *p = w; *p && o < cap;) {
      while (*p == ' ') p++;
      if (!*p) break;
      int l = 0;
      while (p[l] && p[l] != ' ') l++;
      if (i == s_fp_slips[k].pos)
        o += (size_t)snprintf(out + o, cap - o, "%s%s", o ? " " : "", rep);
      else
        o += (size_t)snprintf(out + o, cap - o, "%s%.*s", o ? " " : "", l, p);
      p += l;
      i++;
    }
  }
  kiss_wipe(w, sizeof w);
  return ok && o < cap && i > s_fp_slips[k].pos;
}

// The list goes: hidden at once, so it takes no tap before LVGL deletes it,
// and its row labels zeroed, since they spell seed words. `forget` also
// drops the repairs (a wipe, a new fingerprint screen); BACK keeps them for
// the next OTHER CODE.
static void fp_slips_forget(void) {
  kiss_wipe(s_fp_slips, sizeof s_fp_slips);
  s_fp_nslip = 0;
  s_fp_page = 0;
}

static void fp_slips_close(bool forget) {
  if (s_slipscr) {
    lv_obj_add_flag(s_slipscr, LV_OBJ_FLAG_HIDDEN);
    wt_label_scrub(s_slipscr);
    lv_obj_delete_async(s_slipscr);
    s_slipscr = NULL;
  }
  if (forget) {
    kiss_fpfind_close();               // and a search over this screen
    fp_slips_forget();
  }
}

static void fp_slips_back_cb(lv_event_t *e) {
  (void)e;
  fp_slips_close(false);
}

// A repair: those seed words are staged in place of the typed ones and the
// fingerprint screen is drawn again from them, passphrase kept. The repairs
// of the new words include the old word, so OTHER CODE can go back.
static void fp_slip_pick_cb(lv_event_t *e) {
  const int k = (int)(intptr_t)lv_event_get_user_data(e);
  // Only from a row of the list on show, over a fingerprint screen still up:
  // a row retired with an earlier page carries a slot the new page reuses.
  if (!s_slipscr || !s_fpscr || k < 0 || k >= fp_slips_on_page()) return;
  if (!wt_obj_within(lv_event_get_current_target(e), s_slipscr)) return;
  // The words this list was built from, still staged; if not, the owner
  // compares a fresh fingerprint screen before anything is taken.
  if (kiss_seed_stage_gen() != s_fp_gen) { fp_redraw_restaged(); return; }
  char m[WSEED_MAX_MNEMONIC];
  // The degenerate gate store_and_finish runs on typed words runs here too:
  // a repair is words the owner is about to take, not words already held.
  // Only a judged, clean answer: a decode that failed is not a pass.
  const bool ok = fp_slip_words(k, m, sizeof m)
                  && kiss_seed_degenerate_checked(m) == 0
                  && kiss_seed_stage(m) == 0;
  if (ok) kiss_seed_mark_typed();        // a repair of typed words is typed
  kiss_wipe(m, sizeof m);
  fp_slips_close(false);
  if (!ok) return;                       // the screen under it stays true
  if (s_fpscr) { lv_obj_delete_async(s_fpscr); s_fpscr = NULL; }
  show_fingerprint();
}

static void fp_slips_draw(void);
static void fp_slips_more_cb(lv_event_t *e) {
  (void)e;
  // Only from a list still up, over a fingerprint screen still up.
  if (!s_slipscr || !s_fpscr || s_fp_nslip <= KISS_SLIP_PAGE) return;
  const int pages = kiss_slip_pages(s_fp_nslip);
  fp_slips_close(false);
  if (fp_slips_fill((s_fp_page + 1) % pages)) fp_slips_draw();
  else fp_redraw_restaged();
}

// SEARCH BY FINGERPRINT took seed words: staged in place of the typed ones, as a
// repair is, if they are still the ones this screen was drawn from. The idle
// wipe may have taken the passphrase and this screen during the search: the
// words are staged all the same, and the login under the search asks for the
// passphrase before any code is shown.
//
// Refused (other seed words staged since, the weak seed check, the staging
// itself) it returns false, and the search screens say so: the owner must
// not go on believing the seed words were corrected.
static bool fp_find_found(const char *m) {
  if (kiss_seed_stage_gen() != s_fp_gen) return false;
  const bool ok = kiss_seed_degenerate_checked(m) == 0 && kiss_seed_stage(m) == 0;
  if (!ok) return false;                 // the screen under it stays true
  kiss_seed_mark_typed();
  if (s_fpscr) fp_redraw_restaged();
  return true;
}

// The search left with nothing taken. Other seed words may have been staged
// meanwhile: the fingerprint screen under it is drawn again from them.
static void fp_find_back(void) {
  if (s_fpscr && kiss_seed_stage_gen() != s_fp_gen) fp_redraw_restaged();
}

static void fp_find_open(void) {
  if (!s_fpscr || kiss_seed_stage_gen() != s_fp_gen) { fp_redraw_restaged(); return; }
  char m[WSEED_MAX_MNEMONIC];
  if (kiss_seed_load(m, sizeof m) == 0) {
    fp_slips_close(false);
    kiss_fpfind_open(m, fp_find_found, fp_find_back);
  }
  kiss_wipe(m, sizeof m);
}

static void fp_find_cb(lv_event_t *e) {
  if (!s_slipscr || !wt_obj_within(lv_event_get_current_target(e), s_slipscr)) return;
  fp_find_open();
}

static void fp_slips_cb(lv_event_t *e) {
  (void)e;
  if (s_slipscr || !s_fp_typed || !s_fpscr || kiss_fpfind_active()) return;
  // No look alike keeps the checksum: the search is the only other code.
  if (s_fp_nslip <= 0) { fp_find_open(); return; }
  if (fp_slips_fill(0)) fp_slips_draw();
  else fp_redraw_restaged();
}

// The staged words are not the ones this fingerprint screen showed: it is
// retired and drawn again from what is staged now, for the owner to compare.
static void fp_redraw_restaged(void) {
  fp_slips_close(true);
  if (!s_fpscr) return;
  lv_obj_delete_async(s_fpscr);
  s_fpscr = NULL;
  show_fingerprint();
}

static void fp_slips_draw(void) {
  // The subtitle is the SEED WORDS row the owner just compared, so the code
  // the typed words give and the repairs' codes sit on one screen.
  s_slipscr = wt_screen(lv_screen_active(), tr(STR_L_FP_SLIP_ACT),
                        s_fp_paper[0] ? s_fp_paper : NULL);
  wt_chrome_head(s_slipscr);
  // Clickable, so a tap between its rows stops here. Let through, it landed
  // on the fingerprint screen underneath, where TAP TO OPEN commits.
  lv_obj_add_flag(s_slipscr, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_t *b = wt_lbl(s_slipscr, tr(STR_W_SLIP_B), SX(48), SY(104),
                       wt_body_font(tr(STR_W_SLIP_B), SX(704), SY(70)), WT_INK);
  lv_obj_set_width(b, SX(704));
  lv_label_set_long_mode(b, LV_LABEL_LONG_WRAP);
  lv_obj_update_layout(b);
  int y = SY(104) + lv_obj_get_height(b) + SY(18);
  for (int k = 0; k < fp_slips_on_page(); k++) {
    char m[WSEED_MAX_MNEMONIC], code[12] = "", row[64];
    uint8_t fp[4] = {0};
    const char *w = kiss_lastword_word(s_fp_slips[k].word);
    // A row is built only when its word and its code both were: the pick
    // rebuilds the same words, and it must stage the ones the row showed.
    const bool have = w && fp_slip_words(k, m, sizeof m)
                      && kiss_seed_words_fp(m, fp) == 0;
    if (have)
      snprintf(code, sizeof code, "%02X%02X%02X%02X", fp[0], fp[1], fp[2], fp[3]);
    kiss_wipe(m, sizeof m);
    kiss_wipe(fp, sizeof fp);
    if (!have) continue;
    snprintf(row, sizeof row, tr(STR_W_SLIP_FMT), s_fp_slips[k].pos + 1, w, code);
    lv_obj_t *q = wt_word_action(s_slipscr, LV_SYMBOL_EDIT, row, true, WT_INK,
                                 false, fp_slip_pick_cb, (void *)(intptr_t)k);
    lv_obj_set_pos(q, SX(48), y);
    lv_obj_update_layout(q);
    y += lv_obj_get_height(q) + SY(6);
    kiss_wipe(row, sizeof row);
  }
  // None of these may be it: the search tries every other one mistake.
  lv_obj_t *f = wt_word_action(s_slipscr, LV_SYMBOL_RIGHT, tr(STR_W_FIND_ACT), false,
                               WT_INK, true, fp_find_cb, NULL);
  lv_obj_set_pos(f, SX(48), y + SY(12));
  if (s_fp_nslip > KISS_SLIP_PAGE)
    wt_arrow_action(s_slipscr, tr(STR_H_MORE), false, false, SX(330),
                    WT_ACTION_Y, SX(250), false, fp_slips_more_cb, NULL);
  wt_arrow_action(s_slipscr, tr(STR_C_BACK), true, false, WT_BACK_X,
                  WT_ACTION_Y, SX(140), true, fp_slips_back_cb, NULL);
}

// ---- key-press bubble: the tapped character pops up and rises above the key ----
// (the board has no vibration motor, so feedback is visual)

// Where LVGL put key `id`, in screen pixels. Its own areas, so one bubble serves
// every keyboard whatever its rows are.
static void key_area(uint32_t id, lv_area_t *out) {
  const lv_buttonmatrix_t *m = (const lv_buttonmatrix_t *)s_key_kb;
  lv_area_t at;
  lv_obj_get_coords(s_key_kb, &at);
  *out = m->button_areas[id];
  lv_area_move(out, at.x1, at.y1);
}

static lv_anim_t s_pop_a;
static void pop_ty(void *o, int32_t v)  { lv_obj_set_style_translate_y((lv_obj_t *)o, v, 0); }

// The callout shows the character just typed, a single plaintext char of the
// passphrase, in LVGL's heap: wipe it before it is replaced and when the
// callout hides, or the last char typed would sit in the label buffer until
// the login screen is torn down.
static void pop_wipe_text(void) {
  if (!s_pop_lbl) return;
  const char *t = lv_label_get_text(s_pop_lbl);
  if (t && *t) kiss_wipe((void *)t, strlen(t) + 1);
}

static void pop_hide_cb(lv_timer_t *t) {
  (void)t;
  s_pop_tmr = NULL;
  if (s_pop) lv_obj_add_flag(s_pop, LV_OBJ_FLAG_HIDDEN);
  pop_wipe_text();
}

// ---- key flash: the pressed key lights and fades ----
// The board has no vibration motor, so "the tap registered" has to be carried
// by the eye alone. The callout above the key answers WHAT was typed; this
// answers THAT something was, and it outlives the finger by a beat so a fast
// typist still sees each press land. Opacity only: transform_scale allocates
// an LVGL layer and hangs the device.
static lv_anim_t s_kflash_a;

static void kflash_opa(void *o, int32_t v) {
  lv_obj_set_style_bg_opa((lv_obj_t *)o, (lv_opa_t)v, 0);
  lv_obj_set_style_border_opa((lv_obj_t *)o, (lv_opa_t)v, 0);
}

static void key_flash(uint32_t id) {
  lv_area_t k;
  key_area(id, &k);
  if (!s_kflash) {
    s_kflash = lv_obj_create(lv_obj_get_parent(s_key_kb));
    lv_obj_remove_style_all(s_kflash);
    lv_obj_set_style_radius(s_kflash, SX(10), 0);
    lv_obj_set_style_bg_color(s_kflash, wt_accent(), 0);
    lv_obj_set_style_border_width(s_kflash, 2, 0);
    lv_obj_set_style_border_color(s_kflash, wt_accent(), 0);
    lv_obj_remove_flag(s_kflash, LV_OBJ_FLAG_CLICKABLE);
  }
  lv_anim_delete(s_kflash, kflash_opa);      // retrigger cleanly on a fast repeat
  lv_obj_set_pos(s_kflash, k.x1, k.y1);
  lv_obj_set_size(s_kflash, lv_area_get_width(&k), lv_area_get_height(&k));
  lv_obj_move_foreground(s_kflash);
  if (s_pop) lv_obj_move_foreground(s_pop);  // the callout stays on top of it
  lv_anim_init(&s_kflash_a);
  lv_anim_set_var(&s_kflash_a, s_kflash);
  lv_anim_set_exec_cb(&s_kflash_a, kflash_opa);
  lv_anim_set_path_cb(&s_kflash_a, lv_anim_path_ease_out);
  lv_anim_set_values(&s_kflash_a, 110, 0);
  lv_anim_set_duration(&s_kflash_a, WT_MOTION_MS(190));
  lv_anim_start(&s_kflash_a);
}

static void pop_show(const char *ch, uint32_t id) {
  if (!s_pop) {                             // iPhone-style key callout: larger than the
    s_pop = lv_obj_create(lv_obj_get_parent(s_key_kb));   // key, big glyph, bottom overlapping the
    lv_obj_remove_style_all(s_pop);         // pressed key so it visibly grows out of it
    // A callout, not a control. lv_obj_create makes every object clickable,
    // and this one sits over the key ABOVE the one just pressed for 300 ms:
    // the next tap landing there went to the bubble, and the letter under it
    // was never typed. The key flash below already passes taps through.
    lv_obj_remove_flag(s_pop, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(s_pop, SX(96), SX(96));
    lv_obj_set_style_radius(s_pop, SX(20), 0);
    lv_obj_set_style_bg_color(s_pop, wt_accent_bg(), 0);
    lv_obj_set_style_bg_opa(s_pop, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_pop, 2, 0);
    lv_obj_set_style_border_color(s_pop, wt_accent(), 0);
    lv_obj_set_style_shadow_width(s_pop, SX(18), 0);
    lv_obj_set_style_shadow_color(s_pop, lv_color_hex(0x000000), 0);
    lv_obj_set_style_shadow_opa(s_pop, LV_OPA_60, 0);
    s_pop_lbl = lv_label_create(s_pop);
    lv_obj_set_style_text_color(s_pop_lbl, wt_accent(), 0);
    // mono34, the largest word-capable mono face: the bubble shows whatever
    // key was pressed, so the digits-only 48 face cannot serve it.
    lv_obj_set_style_text_font(s_pop_lbl, wt_font_mono34(), 0);
    lv_obj_center(s_pop_lbl);
  }
  lv_area_t k;
  key_area(id, &k);
  pop_wipe_text();
  lv_label_set_text(s_pop_lbl, ch);
  // Half the bubble, which is SX(96): a bare 48 is only half of it on the
  // wide panel, and on the 3.5in it put every callout 20 px left of its key.
  int px = k.x1 + lv_area_get_width(&k) / 2 - SX(96) / 2;
  if (px < 4) px = 4;
  if (px > SCREEN_W - SX(100)) px = SCREEN_W - SX(100);
  lv_obj_set_pos(s_pop, px, k.y1 - SY(68));       // bottom ~28px into the key = attached to it
  lv_obj_clear_flag(s_pop, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(s_pop);

  // Rise, do not fade. The lift is what the eye reads as "that registered".
  // NOT lv_obj_set_style_opa: the callout has a child label and a shadow, and
  // whole-object opacity makes LVGL render it through a layer buffer. That
  // allocation hangs the device (the same trap as transform_scale) and it hung
  // the simulator on the very first keypress. translate_y is layer free.
  lv_anim_delete(s_pop, pop_ty);
  lv_anim_init(&s_pop_a);
  lv_anim_set_var(&s_pop_a, s_pop);
  lv_anim_set_path_cb(&s_pop_a, lv_anim_path_ease_out);
  lv_anim_set_exec_cb(&s_pop_a, pop_ty);
  lv_anim_set_values(&s_pop_a, SY(10), -SY(6));      // starts low, lifts off the key
  // The lift at half length on the 3.5in; how long the callout STAYS is the
  // timer below, which is a window and keeps its 300ms.
  lv_anim_set_duration(&s_pop_a, WT_MOTION_MS(190));
  lv_anim_start(&s_pop_a);

  // Up for as long as the finger is: keys_touch_cb starts the hide on the lift.
  key_flash(id);
  if (s_pop_tmr) { lv_timer_delete(s_pop_tmr); s_pop_tmr = NULL; }
}

// ---- typing keys act on the lift ----
// A fingertip covers the key it lands on, so a key that types on the press can
// only show a slip after it has happened, behind the dots. The press shows the
// character in the bubble, sliding moves to another key, and the lift types
// what the bubble says. Sliding well above the keyboard types nothing.
//
// Shift, the plane keys and backspace still act on the press: they show their
// own result, and backspace repeats while held. CANCEL and OK act on the lift,
// and sliding off them calls them off (LVGL does that part).
#define KEY_SETTLE_MS 60    // a lifting finger rolls, often onto the next key:
                            // the bubble and the letter both wait this long, so
                            // what is typed is always what was showing
#define KEY_CAPS_MS   800   // resting on ONE letter this long makes it a capital

static bool key_types(const char *t) {
  return t && strlen(t) == 1 && t[0] >= 0x20 && t[0] < 0x7F;
}

static void keys_show(void) {
  char c[2] = { 0, 0 };
  if (s_key_held != LV_BUTTONMATRIX_BUTTON_NONE)
    c[0] = lv_buttonmatrix_get_button_text(s_key_kb, s_key_held)[0];
  if (!c[0]) { pop_hide_cb(NULL); return; }
  if (s_key_upper) c[0] = (char)(c[0] - 'a' + 'A');
  pop_show(c[0] == ' ' ? "_" : c, s_key_held);
  c[0] = 0;
}

// Forget the keyboard: nothing below touches its widgets again, and the bubble
// keeps no letter.
static void keys_drop(void) {
  pop_wipe_text();
  if (s_pop_tmr) { lv_timer_delete(s_pop_tmr); s_pop_tmr = NULL; }
  s_pop = NULL; s_pop_lbl = NULL; s_kflash = NULL; s_key_kb = NULL;
  s_key_live = false; s_key_upper = false;
}

// The typing key under the finger, or NONE in a gap or on any other key.
static uint32_t key_under(const lv_point_t *p) {
  const lv_buttonmatrix_t *m = (const lv_buttonmatrix_t *)s_key_kb;
  for (uint32_t i = 0; i < m->btn_cnt; i++) {
    lv_area_t k;
    key_area(i, &k);
    if (p->x >= k.x1 && p->x <= k.x2 && p->y >= k.y1 && p->y <= k.y2)
      return key_types(lv_buttonmatrix_get_button_text(s_key_kb, i))
             ? i : LV_BUTTONMATRIX_BUTTON_NONE;
  }
  return LV_BUTTONMATRIX_BUTTON_NONE;
}

static void keys_touch_cb(lv_event_t *e) {
  lv_obj_t *kb = lv_event_get_target(e);
  lv_event_code_t code = lv_event_get_code(e);
  if (kb != s_key_kb) return;                 // a screen on its way out
  if (code == LV_EVENT_DELETE) { keys_drop(); return; }

  if (code == LV_EVENT_PRESSED) {
    uint32_t id = lv_buttonmatrix_get_selected_button(kb);
    s_key_upper = false;
    s_key_live = id != LV_BUTTONMATRIX_BUTTON_NONE
              && key_types(lv_buttonmatrix_get_button_text(kb, id));
    if (!s_key_live) return;
    s_key_held = s_key_next = id;
    s_key_t0 = lv_tick_get();
    keys_show();
  } else if (code == LV_EVENT_PRESSING && s_key_live) {
    lv_point_t p;
    lv_area_t at;
    lv_indev_get_point(lv_event_get_indev(e), &p);
    lv_obj_get_coords(kb, &at);
    bool off = p.y < at.y1 - SY(40);
    uint32_t id = off ? LV_BUTTONMATRIX_BUTTON_NONE : key_under(&p);
    if (!off && id == LV_BUTTONMATRIX_BUTTON_NONE) id = s_key_held;
    if (id != s_key_next) { s_key_next = id; s_key_t0 = lv_tick_get(); }
    if (id != s_key_held && lv_tick_elaps(s_key_t0) >= KEY_SETTLE_MS) {
      s_key_held = id;
      s_key_upper = false;
      keys_show();
    } else if (s_key_caps && !s_key_upper && id == s_key_held
               && id != LV_BUTTONMATRIX_BUTTON_NONE
               && lv_tick_elaps(s_key_t0) >= KEY_CAPS_MS) {
      char c = lv_buttonmatrix_get_button_text(kb, id)[0];
      if (c >= 'a' && c <= 'z') { s_key_upper = true; keys_show(); }
    }
    // LVGL lets go of a key the finger leaves, and types on the lift whatever
    // is selected then. Selected is what the bubble shows.
    if (lv_buttonmatrix_get_selected_button(kb) != s_key_held)
      lv_buttonmatrix_set_selected_button(kb, s_key_held);
  } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
    if (s_key_live && s_pop) {
      if (s_pop_tmr) lv_timer_delete(s_pop_tmr);
      s_pop_tmr = lv_timer_create(pop_hide_cb, 150, NULL);
      lv_timer_set_repeat_count(s_pop_tmr, 1);
    }
    s_key_live = false;
    s_key_upper = false;
  }
}

// Which keys wait for the lift, and so never repeat: LVGL repeats a held key
// unless told not to, whether or not it waits for the lift, and resting on one
// to read the bubble typed it over and over. LVGL forgets both with every map.
static void keys_mark(lv_obj_t *kb) {
  const lv_buttonmatrix_t *m = (const lv_buttonmatrix_t *)kb;
  for (uint32_t i = 0; i < m->btn_cnt; i++) {
    const char *t = lv_buttonmatrix_get_button_text(kb, i);
    if (key_types(t) || strcmp(t, tr(STR_C_CANCEL)) == 0
        || strcmp(t, tr(STR_C_OK)) == 0)
      lv_buttonmatrix_set_button_ctrl(kb, i, LV_BUTTONMATRIX_CTRL_CLICK_TRIG |
                                             LV_BUTTONMATRIX_CTRL_NO_REPEAT);
  }
}

// The space bar's own mark, an open bracket lying on its back. Drawn, not
// typed: the key's text has to stay the space it enters.
static void space_mark_cb(lv_event_t *e) {
  lv_obj_t *kb = lv_event_get_target(e);
  if (kb != s_key_kb) return;
  const lv_buttonmatrix_t *m = (const lv_buttonmatrix_t *)kb;
  for (uint32_t i = 0; i < m->btn_cnt; i++) {
    if (strcmp(lv_buttonmatrix_get_button_text(kb, i), " ") != 0) continue;
    lv_area_t k;
    key_area(i, &k);
    const int w = lv_area_get_width(&k) * 2 / 5, h = SY(12), t = 2;
    const int x = k.x1 + (lv_area_get_width(&k) - w) / 2;
    const int y = k.y1 + (lv_area_get_height(&k) - h) / 2;
    const lv_area_t bar[3] = {
      { x, y, x + t - 1, y + h - 1 },
      { x + w - t, y, x + w - 1, y + h - 1 },
      { x, y + h - t, x + w - 1, y + h - 1 },
    };
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = INK_COL;
    for (int b = 0; b < 3; b++) lv_draw_rect(lv_event_get_layer(e), &d, &bar[b]);
    return;
  }
}

void kiss_keys_attach(lv_obj_t *kb, bool hold_caps) {
  keys_drop();
  s_key_kb = kb;
  s_key_caps = hold_caps;
  // A slide is a move between keys, never a scroll of whatever is behind them.
  lv_obj_remove_flag(kb, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_CHAIN);
  keys_mark(kb);
  lv_obj_add_event_cb(kb, keys_touch_cb, LV_EVENT_PRESSED, NULL);
  lv_obj_add_event_cb(kb, keys_touch_cb, LV_EVENT_PRESSING, NULL);
  lv_obj_add_event_cb(kb, keys_touch_cb, LV_EVENT_RELEASED, NULL);
  lv_obj_add_event_cb(kb, keys_touch_cb, LV_EVENT_PRESS_LOST, NULL);
  lv_obj_add_event_cb(kb, keys_touch_cb, LV_EVENT_DELETE, NULL);
  lv_obj_add_event_cb(kb, space_mark_cb, LV_EVENT_DRAW_POST, NULL);
}

// ---- keyboard events ----
static void kb_cb(lv_event_t *e) {
  lv_obj_t *kb = lv_event_get_target(e);
  uint32_t id = lv_buttonmatrix_get_selected_button(kb);
  const char *txt = lv_buttonmatrix_get_button_text(kb, id);
  if (!txt) return;

  // shift: tap once for a single capital, HOLD it to lock (kb_long_cb), or tap
  // twice quickly for the same lock. Tapping the locked key unlocks. All three
  // are what a phone keyboard does.
  // Where shift goes is decided by the state we are IN, not by the label. The
  // old code read txt[0] == 'A' to tell "ABC" (go upper) from "abc" (go lower),
  // and those two labels are now one glyph, so the label can no longer answer
  // it. The state always could.
  if (strcmp(txt, KEY_SHIFT) == 0 || strcmp(txt, KEY_CAPS) == 0) {
    if (s_caps_lock) {                 // locked: this tap unlocks, back to lower
      s_caps_lock = false; s_one_shot = false; s_shift_t0 = 0;
      // a slow tap to UNLOCK must not be read as a hold and re-lock instantly
      s_hold_lock_ok = false;
      kb_plane(kb, MAP_LOWER);
    } else {
      bool dbl = s_shift_t0 && lv_tick_elaps(s_shift_t0) < SHIFT_DBL_MS;
      s_shift_t0 = lv_tick_get();
      s_hold_lock_ok = true;
      if (dbl)             { s_caps_lock = true; s_one_shot = false; kb_plane(kb, MAP_CAPS); }
      else if (s_one_shot) { s_one_shot = false; kb_plane(kb, MAP_LOWER); }
      else                 { s_one_shot = true;  kb_plane(kb, MAP_UPPER); }
    }
  }
  // "abc" only ever appears on the two symbol planes now, so it needs its own
  // arm. It used to fall through the shift branch above and land in the "go to
  // lowercase" leg by accident, which also silently dropped you out of caps
  // lock: s_caps_lock stayed true while the lowercase plane was showing. Coming
  // back to the plane you left is both more obvious and more honest.
  else if (strcmp(txt, KEY_ABC) == 0) {
    s_one_shot = false;
    kb_plane(kb, s_caps_lock ? MAP_CAPS : MAP_LOWER);
  }
  else if (strcmp(txt, KEY_SYM) == 0)  kb_plane(kb, MAP_SYM);
  else if (strcmp(txt, KEY_SYM2) == 0) kb_plane(kb, MAP_SYM2);
  else if (strcmp(txt, tr(STR_C_CANCEL)) == 0) {
    if (s_pp_kef) pp_kef_cancel();         // back to the passphrase, not out
    else if (s_kef_mode) {
      // Nothing staged, nothing derived: fold the keyboard and hand the
      // screen back to whichever flow borrowed it.
      void (*cb)(void) = s_kef_cancel_cb;
      wipe_and_close();
      if (cb) cb();
    }
    else if (s_backup_verify_pass) {
      // This rehearsal is optional. Cancel returns to the warning with the
      // unverified red state; it does not abandon the wallet just created.
      s_backup_verify_pass = false;
      kiss_wipe(s_pass, sizeof s_pass);
      s_plen = 0;
      s_caret = 0;
      entry_refresh();
      setup_warn_screen();
    }
    else if (s_setup_mode && !s_pass_later) show_cancel_confirm(); // don't throw away a fresh seed on one tap
    else {
      // Normal login (nothing to lose) and add-later (the window's staged
      // seed does not exist). The add-later case owes a return: it opened
      // from Settings, so CANCEL goes back there rather than to the game.
      bool later = s_pass_later;
      void (*cb)(void) = s_unlocked_cb;
      // Seed words read off a SeedKeeper card wait here for the passphrase;
      // walking away must not leave them for the next unlock.
      if (kiss_seed_temp_open() && !kiss_session_live()) kiss_seed_drop_temp();
      wipe_and_close();
      if (later && cb) cb();
    }
  }
  else if (strcmp(txt, tr(STR_C_OK)) == 0) {
    if (s_pp_kef) pp_kef_ok();
    else if (s_kef_mode) {
      if (s_plen == 0) return;               // an empty password locks nothing
      if (s_kef_create && !s_kef_first_done && pass_bits() < 40) {
        show_weak_confirm();                 // offline guessing is the threat
                                             // and it never gets tired
      } else if (s_kef_create && !s_kef_first_done) {
        kef_accept_first();
      } else if (s_kef_create && strcmp(s_kef_first, s_pass) != 0) {
        kiss_wipe(s_kef_first, sizeof s_kef_first);
        s_kef_first_done = false;
        kiss_wipe(s_pass, sizeof s_pass);
        s_plen = 0;
        s_caret = 0;
        cap_set(tr(STR_L_NO_MATCH), lv_color_hex(0xFF4D5E), true);
        entry_refresh();
      } else {
        // The derive takes a visible moment (100k PBKDF2 on the device);
        // say so before blocking, or OK reads as a dead key.
        // "unlocking your backup" is the KEF noun and it is wrong for a
        // passphrase: nothing is being opened, a fingerprint is being
        // rederived. The rehearsal's own prompt stands instead, which is the
        // instruction the owner is still carrying out.
        cap_set(tr(s_card_pin    ? STR_L_CARD_PIN
                 : s_kef_pass    ? STR_L_VERIFY_PASS
                 : s_kef_create  ? STR_L_KEF_LOCKING : STR_L_KEF_UNLOCKING),
                MUT_COL, true);
        lv_refr_now(NULL);
        int rc = s_kef_check_cb ? s_kef_check_cb(s_pass, (size_t)s_plen) : -1;
        if (rc != 0) {
          kiss_wipe(s_pass, sizeof s_pass);
          s_plen = 0;
          s_caret = 0;
          s_show = false;
          if (s_showbtn_lbl) lv_label_set_text(s_showbtn_lbl, LV_SYMBOL_EYE_OPEN);
          // The passphrase rehearsal has its own refusal, and it is the one
          // that says what actually happened: the answer was not wrong about
          // a password, it opens DIFFERENT KEYS. Same string the setup
          // rehearsal has always used for the same moment.
          cap_set(tr(s_card_pin    ? STR_L_CARD_PIN_LEN
                   : s_kef_pass    ? STR_L_BACKUP_PASS_BAD
                   : s_kef_create  ? STR_L_KEF_FAIL : STR_L_KEF_BAD),
                  lv_color_hex(0xFF4D5E), true);
          entry_refresh();
        } else {
          void (*cb)(void) = s_kef_done_cb;
          wipe_and_close();
          if (cb) cb();
        }
      }
    }
    else if (s_backup_verify_pass) {
      uint8_t fp[4] = {0};
      bool match = kiss_fingerprint(s_plen ? s_pass : NULL, fp) == 0
                && kiss_rehearse_pass_ok(fp, s_last_fp);
      kiss_wipe(fp, sizeof fp);
      kiss_wipe(s_pass, sizeof s_pass);
      s_plen = 0;
      s_caret = 0;
      s_show = false;
      s_flash = false;
      if (s_showbtn_lbl) lv_label_set_text(s_showbtn_lbl, LV_SYMBOL_EYE_OPEN);
      if (!match) {
        cap_set(tr(STR_L_BACKUP_PASS_BAD), WT_STOP, true);
        entry_refresh();
      } else {
        s_backup_verify_pass = false;
        s_backup_verified = true;
        kiss_backup_mark(s_last_fp);   // and it outlives this session now
        entry_refresh();
        setup_warn_screen();
      }
    }
    // Restoring: one entry, and the fingerprint on the next screen is the
    // check. See s_restore_mode.
    else if (s_setup_mode && s_restore_mode) {
      kiss_wipe(s_first, sizeof s_first);
      show_fingerprint();
    }
    // Empty, in setup: THE decoy path, and the only one now that the intro
    // screen's NO PASSPHRASE button is gone. Empty is the whole point, so
    // state the emptiness rather than inheriting it -- show_fingerprint
    // derives from s_plen, and a buffer this arm never wrote is not a
    // promise. There is no secret here to call weak, and the weak card
    // refuses rather than asking, so leaving empty on this arm would have
    // made OK a dead key on a screen where a dead key reads as a missed
    // touch. BACK from the fingerprint uncovers this keyboard, so an
    // accidental empty costs one tap to undo.
    else if (s_setup_mode && !s_first_done && s_plen == 0) {
      kiss_wipe(s_pass, sizeof s_pass);
      s_plen = 0;
      s_caret = 0;
      kiss_wipe(s_first, sizeof s_first);
      show_fingerprint();
    }
    else if (s_setup_mode && !s_first_done && pass_bits() < 40) {
      show_weak_confirm();                   // a dead end: BACK, and lengthen it
    } else if (s_setup_mode && !s_first_done) {
      // setup: capture the first entry, demand it again — a typo here is an
      // unreproducible passphrase (= lost coins) later
      setup_accept_first();
    } else if (s_setup_mode && strcmp(s_first, s_pass) != 0) {
      kiss_wipe(s_first, sizeof s_first);
      s_first_done = false;
      kiss_wipe(s_pass, sizeof s_pass);
      s_plen = 0;
      s_caret = 0;
      cap_set(tr(STR_L_NO_MATCH), lv_color_hex(0xFF4D5E), true);
      entry_refresh();
    } else {
      kiss_wipe(s_first, sizeof s_first);
      show_fingerprint();
    }
  }
  else if (strcmp(txt, LV_SYMBOL_BACKSPACE) == 0) {
    pass_edit_delete(s_pass, &s_plen, &s_caret);
    s_flash = false;
    setup_cap_reset();                       // editing cancels a weak-ack prompt
    entry_refresh();
  } else if (strlen(txt) == 1 && txt[0] >= 0x20 && txt[0] < 0x7F) {
    // printable ASCII only (spec, v1)
    char c = s_key_upper ? (char)(txt[0] - 'a' + 'A') : txt[0];
    if (pass_edit_insert(s_pass, PASS_MAX, &s_plen, &s_caret, c)) {
      setup_cap_reset();
      flash_last();
    }
    if (s_one_shot) {                        // one capital, then back to lowercase
      s_one_shot = false;
      kb_plane(kb, MAP_LOWER);
    }
  }
}

// Hold the SHIFT key -> caps lock on. (Holding a LETTER for its capital is
// keys_touch_cb's.) Shift acts on the press, so by the time the hold is
// recognised the plane has already flipped: read whichever shift label is
// showing NOW, not the one that was tapped. KEY_ABC is not in this set: it
// belongs to the symbol planes, and holding it should not lock capitals.
static void kb_long_cb(lv_event_t *e) {
  lv_obj_t *kb = lv_event_get_target(e);
  uint32_t id = lv_buttonmatrix_get_selected_button(kb);
  const char *txt = lv_buttonmatrix_get_button_text(kb, id);
  if (!txt) return;
  if (strcmp(txt, KEY_SHIFT) != 0 && strcmp(txt, KEY_CAPS) != 0) return;
  if (!s_hold_lock_ok) return;              // this press was the unlock tap
  s_hold_lock_ok = false;
  s_caps_lock = true; s_one_shot = false; s_shift_t0 = 0;
  kb_plane(kb, MAP_CAPS);
}

// ---- passphrase from a QR ----
// The scanned text becomes the passphrase exactly as decoded, including case
// and spaces: a passphrase that cannot be reproduced byte for byte is a wallet
// nobody can reopen. Refuse anything the keyboard could not have typed, for
// the same reason (see the printable-ASCII rule above), and say so: a refusal
// with no word looked like the scan had simply not happened.
// The scan screen closes itself before calling back, so the keyboard underneath
// is already visible again: fill it in place rather than rebuilding it (which
// kiss_login_open would refuse to do anyway while a login is open).
static bool pp_typeable(const char *txt, size_t len) {
  if (len == 0 || len > PASS_MAX) return false;
  for (size_t i = 0; i < len; i++)
    if (txt[i] < 0x20 || txt[i] > 0x7E) return false;
  return true;
}

static void pp_fill(const char *txt, size_t len) {
  memcpy(s_pass, txt, len);
  s_pass[len] = 0;
  s_plen = (int)len;
  s_caret = s_plen;             // a scan fills the field; typing continues at the end
}

// Leave the password step. The caption goes back to what the passphrase
// screen said before the scan; the envelope and the held text are wiped.
static void pp_kef_leave(void) {
  s_pp_kef = false;
  kiss_wipe(s_pp_env, sizeof s_pp_env);
  s_pp_env_len = 0;
  kiss_wipe(s_pp_hold, sizeof s_pp_hold);
  s_pp_hold_len = 0;
  if (s_pp_cap_txt) cap_set(s_pp_cap_txt, s_pp_cap_col, s_pp_cap_alert);
}

static void pp_clear_entry(void) {
  kiss_wipe(s_pass, sizeof s_pass);
  s_plen = 0;
  s_caret = 0;
  s_show = false;
  if (s_showbtn_lbl) lv_label_set_text(s_showbtn_lbl, LV_SYMBOL_EYE_OPEN);
}

// 1 = the scan was an encrypted QR and has been handled (password step or
// refusal); 0 = not an envelope, the plain text path should have it. Same
// gate the restore scan uses (kef_route in kiss_setup.c): an envelope this
// device cannot open is refused before a password is asked for.
static int pp_kef_route(const char *txt, size_t len) {
  const uint8_t *raw = (const uint8_t *)txt;
  size_t un_len = 0;
  if (kef_unarmor(raw, len, s_pp_unarm, sizeof s_pp_unarm, &un_len) == 0) {
    raw = s_pp_unarm;
    len = un_len;
  }
  int routed = 0;
  if (kef_sniff(raw, len)) {
    routed = 1;
    kef_env_t e;
    if (len <= sizeof s_pp_env && kef_parse(raw, len, &e) == 0
        && kef_can_open(e.version) && e.iter_eff <= KEF_MAX_EFF_ITER) {
      scan_cap_restore();
      if (!s_pp_kef) {          // a second scan keeps the first one's hold
        memcpy(s_pp_hold, s_pass, (size_t)s_plen);
        s_pp_hold[s_plen] = 0;
        s_pp_hold_len = s_plen;
        s_pp_cap_txt = s_cap_txt;
        s_pp_cap_col = s_cap_col;
        s_pp_cap_alert = s_cap_alert;
      }
      memcpy(s_pp_env, raw, len);
      s_pp_env_len = len;
      s_pp_kef = true;
      pp_clear_entry();
      cap_set(tr(STR_L_KEF_PASS_OPEN), MUT_COL, false);
      entry_refresh();
    } else {
      scan_cap_refuse();        // and leave what was typed
    }
  }
  kiss_wipe(s_pp_unarm, sizeof s_pp_unarm);
  return routed;
}

static void pp_kef_ok(void) {
  if (s_plen == 0) return;      // an empty password opens nothing
  cap_set(tr(STR_L_KEF_UNLOCKING), MUT_COL, true);   // 100k PBKDF2: say so
  lv_refr_now(NULL);
  uint8_t plain[KEF_MAX_ENV];
  size_t n = 0;
  int rc = kiss_kef_open(s_pass, (size_t)s_plen, s_pp_env, s_pp_env_len,
                         plain, sizeof plain, &n);
  pp_clear_entry();
  if (rc != 0) {
    // Wrong password and damaged envelope read the same (kiss_kef.h).
    cap_set(tr(STR_L_KEF_BAD), lv_color_hex(0xFF4D5E), true);
    entry_refresh();
    return;
  }
  const bool ok = pp_typeable((const char *)plain, n);
  if (ok) pp_fill((const char *)plain, n);
  else pp_fill(s_pp_hold, (size_t)s_pp_hold_len);   // as a refused scan:
                                                    // leave what was typed
  kiss_wipe(plain, sizeof plain);
  pp_kef_leave();
  if (!ok) scan_cap_refuse();
  entry_refresh();
}

static void pp_kef_cancel(void) {
  pp_clear_entry();
  pp_fill(s_pp_hold, (size_t)s_pp_hold_len);
  pp_kef_leave();
  entry_refresh();
}

static void pp_scan_text_cb(const char *txt, size_t len) {
  if (!s_login) return;
  if (pp_kef_route(txt, len)) return;
  if (!pp_typeable(txt, len)) {
    scan_cap_refuse();                      // and leave what was typed
    return;
  }
  if (s_pp_kef) pp_kef_cancel();            // a plain QR replaces the step
  scan_cap_restore();
  pp_fill(txt, len);
  entry_refresh();
}

static void pp_scan_cancel_cb(void) { }     // the keyboard was never torn down

// Each close clears the handle only when it is closing the warning the handle
// names, so a stale event can never leave a live warning unnamed.
static void pp_scan_warn_drop(lv_obj_t *w) {
  lv_obj_delete_async(w);
  if (s_scan_warn == w) s_scan_warn = NULL;
}

static void pp_scan_go_cb(lv_event_t *e) {
  pp_scan_warn_drop((lv_obj_t *)lv_event_get_user_data(e));
  kiss_scan_open_raw(lv_screen_active(), KISS_SCAN_TASK_PASS,
                     pp_scan_text_cb, pp_scan_cancel_cb);
}

static void pp_scan_back_cb(lv_event_t *e) {
  pp_scan_warn_drop((lv_obj_t *)lv_event_get_user_data(e));
}

static void pp_scan_warn_cb(lv_event_t *e) {
  (void)e;
  // One at a time. A tap on the warning's empty head used to fall through to
  // the SCAN key under it and stack a second warning, which the lock's
  // teardown never knew about.
  if (s_scan_warn) return;
  lv_obj_t *scr = wt_screen(lv_screen_active(), tr(STR_L_SCAN_WARN_T),
                            tr(STR_L_SCAN_WARN_S));
  wt_chrome_head(scr);                  // the head every other page wears
  lv_obj_move_foreground(scr);
  // And modal: it takes every touch that lands on it, so nothing reaches the
  // keyboard underneath while it is up.
  lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);
  s_scan_warn = scr;
  // Keep the disclosure and the seed-word risk in separate labelled rows.
  const char *body = tr(STR_L_SCAN_WARN_B);
  const char *split = strstr(body, "\n\n");
  char disclosure[512];
  snprintf(disclosure, sizeof disclosure, "%.*s",
           split ? (int)(split - body) : (int)strlen(body), body);
  wt_fact_t facts[2] = {
      { .cap = tr(STR_L_PASSPHRASE_CAP), .val = disclosure,
        .icon = WT_ICON_SECRET },
      { .cap = tr(STR_T_SEED_CAP), .val = split ? split + 2 : "",
        .icon = WT_ICON_LOCK },
  };
  wt_facts(scr, SY(110), facts, split ? 2 : 1);
  wt_arrow_action(scr, tr(STR_L_SCAN_GO), false, true, WT_ACT_X, WT_ACTION_Y,
                  SX(300), false, pp_scan_go_cb, scr);
  wt_arrow_action(scr, tr(STR_C_BACK), true, false, WT_BACK_X, WT_ACTION_Y,
                  SX(140), true, pp_scan_back_cb, scr);
}

static void show_cb(lv_event_t *e) {
  (void)e;
  s_show = !s_show;
  // Hiding returns the caret to the end. Editing mid-string behind the dots is
  // blind, and the masked view truncates past 78 characters anyway, so the
  // caret could sit somewhere the owner cannot see.
  if (!s_show) s_caret = s_plen;
  // The MARK, not the word. See the toggle's own comment where it is built.
  lv_label_set_text(s_showbtn_lbl,
                    s_show ? LV_SYMBOL_EYE_CLOSE : LV_SYMBOL_EYE_OPEN);
  entry_refresh();
}

// Tap a character to put the caret there. SHOW only, for the reason above.
//
// lv_label_get_letter_on wants a point relative to the object's own top-left
// and subtracts the padding itself, so hand it the raw offset from coords.x1.
// It answers with the index of the glyph whose cell the tap landed in, which
// on its own always puts the caret BEFORE that glyph: tapping a character and
// pressing backspace would then delete its neighbour. Comparing against the
// glyph's midpoint is what makes "tap the character you want gone" work.
// With the letters hidden or none typed the line has nothing to edit, so it
// takes no taps: its tap area reaches the pills above it.
static void entry_hit_cb(lv_event_t *e) {
  if (!s_show || s_plen == 0) lv_event_get_hit_test_info(e)->res = false;
}

static void entry_tap_cb(lv_event_t *e) {
  if (!s_show || s_plen == 0 || !s_entry) return;
  lv_indev_t *indev = lv_event_get_indev(e);
  if (!indev) return;

  lv_point_t pt;
  lv_indev_get_point(indev, &pt);
  lv_area_t a;
  lv_obj_get_coords(s_entry, &a);
  lv_point_t rel = { pt.x - a.x1, pt.y - a.y1 };

  lv_obj_update_layout(s_entry);
  int c = (int)lv_label_get_letter_on(s_entry, &rel, false);
  if (c < 0) c = 0;
  if (c > s_plen) c = s_plen;

  if (c < s_plen) {
    int32_t pad_l = lv_obj_get_style_pad_left(s_entry, LV_PART_MAIN);
    lv_point_t p0, p1;
    lv_label_get_letter_pos(s_entry, (uint32_t)c, &p0);
    lv_label_get_letter_pos(s_entry, (uint32_t)(c + 1), &p1);
    // Only when both sit on the same line. A glyph at a wrap point has its
    // successor on the next line, where a midpoint in x means nothing.
    if (p1.y == p0.y && rel.x - pad_l > (p0.x + p1.x) / 2) c++;
  }

  s_caret = c;
  s_flash = false;                  // the flashed character is no longer the newest
  caret_refresh();
}

void kiss_ui_ensure_indev(void) { ensure_indev(); }

// setup-only interstitial: the passphrase deserves one calm screen of WHY
// before the keyboard appears (meter + type-twice enforce the HOW).
static void (*s_setup_next_cb)(void);
static void pp_intro_go_cb(lv_event_t *e) {
  (void)e;
  lv_obj_delete_async(s_pp_intro);
  s_pp_intro = NULL;
  kiss_login_open(s_setup_next_cb);
}

// The other half of the choice, and it was missing. A wallet with no passphrase
// is not an edge case here: it has its own warning screen (L_WARN_T_NOPASS),
// its own fingerprint notes, and the duress chooser deliberately refuses to
// appear for it (setup_warn_ok_cb) -- all of it written and translated. The
// only thing the device never had was a way to CHOOSE it. Reaching it meant
// pressing OK on an empty keyboard and then overriding a card that says a
// short passphrase is easier to guess, which is the wrong warning for a
// passphrase that does not exist and frames a legitimate choice as a mistake.
//
// CREATE PASSPHRASE keeps the primary slot, so the default still steers the way
// it always did. This action only stops the device lying about the alternative.

void kiss_login_open_restore(void (*unlocked_cb)(void)) {
  s_restore_mode = true;
  kiss_login_open_setup(unlocked_cb);
}

void kiss_login_open_setup(void (*unlocked_cb)(void)) {
  // Not cleared here: kiss_login_open_restore sets it and calls straight in.
  // Every other path through the wizard reaches this function without it set,
  // and login_teardown puts it back.
  s_setup_mode = true;
  s_first_done = false;
  s_backup_verified = false;
  s_backup_verify_pass = false;
  s_first[0] = 0;
  ensure_indev();
  s_setup_next_cb = unlocked_cb;
  // No subtitle: the trail owns that row. The subtitle read "last step: with
  // a passphrase, or without", which is the choice this screen no longer
  // offers.
  lv_obj_t *scr = wt_screen(lv_screen_active(), tr(STR_L_PPINTRO_T), NULL);
  // The mono title and its cursor block, like every other page on the system.
  // Without it this screen sat beside the seed explainer wearing a different
  // head, which is the pair reading as two products all over again.
  wt_chrome_head(scr);
  s_pp_intro = scr;
  {
    char trail[96];
    snprintf(trail, sizeof trail, "%s / %s", tr(STR_G_TRAIL_SETUP),
             tr(STR_H_TRAIL_TERMS));
    wt_trail(scr, WT_ICON_WHAT, trail, false);
  }

  // THE WITH-OR-WITHOUT CHOICE IS GONE. Since the decoy release an empty
  // passphrase IS the decoy signer -- its own fingerprint, pairs with a
  // coordinator, signs real transactions -- so a screen offering NO
  // PASSPHRASE as a peer button was offering the decoy as though it were a
  // mode of the real signer. It states the fact instead, in a row, and has
  // one way forward.
  //
  // Nothing is lost. Leaving the field empty and pressing OK lands in exactly
  // the same place as the button did (the s_plen == 0 arm in the keyboard's
  // OK, which wipes and goes straight to the fingerprint), and BACK from the
  // fingerprint uncovers the keyboard, so "actually, set one" is still one
  // tap. What goes is the framing.
  //
  // The card and its wt_diagram_fp go for the same reason they went from the
  // seed explainer: the equation drew "words + passphrase -> keys", which is
  // what the headline says. Both wt_why_blocks and the wt_body_font2_head
  // measurement go with them.
  wt_fact_t facts[3] = {
      { .cap = tr(STR_L_PPINTRO_F1_C), .val = tr(STR_L_PPINTRO_F1_V),
        .icon = WT_ICON_LOCK },
      { .cap = tr(STR_L_PPINTRO_F2_C), .val = tr(STR_L_PPINTRO_F2_V),
        .icon = WT_ICON_SECRET },
      { .cap = tr(STR_G_TECHNICAL), .val = tr(STR_T_PASS_TERM),
        .icon = LV_SYMBOL_LIST },
  };
  // After an encrypted backup opens, this is the next screen, and the plain
  // paragraph let "backup opened" read as "keys recovered". It says what the
  // backup gave back -- the seed words -- and that the passphrase still picks
  // which keys those are.
  const bool from_kef = s_restore_mode && kiss_seed_source() == WSEED_SRC_KEF;
  wt_explain(scr, tr(STR_L_PPINTRO_HEAD),
             tr(from_kef ? STR_L_PPINTRO_B_KEF : STR_L_PPINTRO_B), facts, 3);

  // One action, in the corner where the primary lives. TYPE IT also retires
  // the s_restore_mode branch: CREATE PASSPHRASE was an instruction to invent
  // one, which is wrong for words being restored, and PASSPHRASE alone read
  // as a label rather than an action.
  wt_arrow_action(scr, tr(STR_L_PP_TYPE_IT), false, true, SX(552), WT_ACTION_Y,
                  SX(200), true, pp_intro_go_cb, NULL);
}

// font_for_both lived here: it sized a label for BOTH of the strings it swaps
// between, so SHOW could not clip HIDE. It went with the words. The one caller
// was the passphrase toggle, which is an eye now and cannot clip in any
// language, and a helper kept for a caller that no longer exists is a warning
// on the device build and a thing the next reader has to rule out.

// "ADD A PASSPHRASE" from Settings: the same type-twice, weak-ack, warning
// and fingerprint reveal the wizard's passphrase step runs -- minus the staged
// seed. There is none: the signer's wallet is already committed, and the
// passphrase only derives the session. s_pass_later diverts the two staging
// touchpoints (fp_tap_cb's commit and the cancel overlay's one-tap shield).
void kiss_login_open_add_later(void (*unlocked_cb)(void))
{
  kiss_login_open_setup(unlocked_cb);
  s_pass_later = true;
}

void kiss_login_open(void (*unlocked_cb)(void)) {
  if (kiss_ui_active()) return;
  ensure_indev();
  s_unlocked_cb = unlocked_cb;
  // localized CANCEL and OK on every plane, CAPS included (slots 32 and 34 =
  // button ids 29 and 31; slot 33 is the space key, width 3, and must keep
  // its single space). kb_cb compares against the same tr() pointers, so the
  // matches are exact. CAPS used to keep the static literals, so caps lock
  // showed "CANCEL"/"OK" in every locale (hr-HR: OTKAŽI / U REDU). On the
  // 3.5in a gap key stands before each of CANCEL and the space, so the slots
  // are 33 and 36.
#if KISS_NARROW
  enum { SLOT_CANCEL = 33, SLOT_OK = 36 };
#else
  enum { SLOT_CANCEL = 32, SLOT_OK = 34 };
#endif
  MAP_LOWER[SLOT_CANCEL] = MAP_UPPER[SLOT_CANCEL] = MAP_CAPS[SLOT_CANCEL] =
      MAP_SYM[SLOT_CANCEL] = MAP_SYM2[SLOT_CANCEL] = tr(STR_C_CANCEL);
  MAP_LOWER[SLOT_OK] = MAP_UPPER[SLOT_OK] = MAP_CAPS[SLOT_OK] =
      MAP_SYM[SLOT_OK] = MAP_SYM2[SLOT_OK] = tr(STR_C_OK);

  s_login = lv_obj_create(lv_screen_active());
  lv_obj_remove_style_all(s_login);
  lv_obj_set_size(s_login, SCREEN_W, SCREEN_H);
  lv_obj_set_style_bg_color(s_login, BG_COL, 0);
  lv_obj_set_style_bg_opa(s_login, LV_OPA_COVER, 0);

  s_cap = lv_label_create(s_login);
  lv_obj_set_width(s_cap, CAP_W);          // stop long alerts under SCAN/SHOW
  lv_label_set_long_mode(s_cap, LV_LABEL_LONG_WRAP);
  // "CREATE YOUR PASSPHRASE" over a keyboard where the owner is RE-ENTERING one
  // they already have is an instruction to invent a second one, which opens a
  // different wallet. Restoring gets the plain caption the ordinary unlock uses.
  cap_set(s_kef_mode
              ? tr(s_card_pin    ? STR_L_CARD_PIN
                 : s_kef_pass    ? STR_L_VERIFY_PASS
                 : s_kef_create  ? STR_L_KEF_PASS_NEW : STR_L_KEF_PASS_OPEN)
          : s_setup_mode && !s_restore_mode ? tr(STR_L_CREATE_YOUR_PASS)
                                            : tr(STR_L_PASSPHRASE_CAP),
          MUT_COL, false);

  // show/hide toggle (top-right, inset from the panel's right overscan)
  lv_obj_t *showbtn = lv_button_create(s_login);
  lv_obj_set_style_bg_color(showbtn, KEY_COL, 0);
  lv_obj_set_style_shadow_width(showbtn, 0, 0);
#if KISS_NARROW
  lv_obj_set_size(showbtn, EYE_W, PILL_H);
  lv_obj_set_pos(showbtn, EYE_X, PILL_Y);
#else
  lv_obj_set_size(showbtn, SX(92), SY(40));
  lv_obj_set_pos(showbtn, SX(650), SY(18));
#endif
  lv_obj_add_event_cb(showbtn, show_cb, LV_EVENT_CLICKED, NULL);
  // AN EYE, not the word, and this is the one control on the device where the
  // mark is not a preference. The button is 92px wide and the label lane is 84.
  // "HIDE" fits. VERBERGEN wants 118px, and so do MASQUER, NASCONDI, ПОКАЗАТЬ,
  // OCULTAR, ZOBRAZIT and three more -- nine languages clipped mid word.
  //
  // Growing the box is not available: the caption ends at 534, SCAN sits at
  // 550..642, this at 650..742, and the panel's right overscan is what is left.
  // Two 130px buttons do not fit in that 250px, and font_for_both already falls
  // all the way to font14 and still overflows, which is the floor.
  //
  // So the house rule settles it -- prefer a mark to a word wherever the mark
  // is unambiguous -- and an eye on a password field is as unambiguous as marks
  // get. It costs no translation, cannot clip, and is the same in all 21.
  // U+F06E and U+F070 are both in SYMS already, at every size.
  s_showbtn_lbl = lv_label_create(showbtn);
  lv_label_set_text(s_showbtn_lbl, LV_SYMBOL_EYE_OPEN);
  lv_obj_set_style_text_color(s_showbtn_lbl, MUT_COL, 0);
  // 18 px on the 3.5in: the 14 px eye was a speck in a 32 px pill.
  lv_obj_set_style_text_font(s_showbtn_lbl, KISS_NARROW ? wt_font28() : wt_font23(), 0);
  lv_obj_center(s_showbtn_lbl);

  // SCAN: a passphrase kept as a QR (some owners do). Gated behind one warning
  // screen, the same pattern as the scan-key export, because a passphrase in a
  // QR is only as private as wherever that QR lives. Not offered for a KEF
  // password: that flow is already inside a QR ritual, and a second camera
  // hop from a password screen is a surface nobody asked for.
  if (!s_kef_mode) {
    lv_obj_t *sb = lv_button_create(s_login);
    lv_obj_set_style_bg_color(sb, KEY_COL, 0);
    lv_obj_set_style_shadow_width(sb, 0, 0);
#if KISS_NARROW
    lv_obj_set_size(sb, SCAN_W, PILL_H);
    lv_obj_set_pos(sb, SCAN_X, PILL_Y);
#else
    lv_obj_set_size(sb, SX(92), SY(40));
    lv_obj_set_pos(sb, SX(550), SY(18));
#endif
    lv_obj_add_event_cb(sb, pp_scan_warn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sl = lv_label_create(sb);
    lv_label_set_text(sl, tr(STR_L_SCAN_BTN));
    lv_obj_set_style_text_color(sl, MUT_COL, 0);
#if KISS_NARROW
    lv_obj_set_style_text_font(sl, wt_body_font(tr(STR_L_SCAN_BTN), SCAN_W - 8, PILL_H - 8), 0);
#else
    lv_obj_set_style_text_font(sl, wt_body_font(tr(STR_L_SCAN_BTN), SX(84), SY(32)), 0);
#endif
    lv_obj_center(sl);
  }

  s_entry = lv_label_create(s_login);
  lv_obj_set_style_text_font(s_entry, wt_font28(), 0);
  lv_obj_set_width(s_entry, SX(704));
  lv_label_set_long_mode(s_entry, LV_LABEL_LONG_SCROLL);   // long passphrases scroll
  lv_obj_set_style_text_align(s_entry, LV_TEXT_ALIGN_CENTER, 0);
#if KISS_NARROW
  lv_obj_set_pos(s_entry, SX(48), ENTRY_Y);
#else
  lv_obj_set_pos(s_entry, SX(48), SY(92));
#endif
  // Tap-to-edit. One line of font28 is a 34px target, which is mean for a
  // fingertip, so the touch area is widened without moving the layout.
  lv_obj_add_flag(s_entry, LV_OBJ_FLAG_CLICKABLE);
  // On the 3.5in 20 px covered the bottom 12 of the eye and SCAN, drawn 8 px
  // above. A near miss snaps to whichever is nearer (see snap_for).
  lv_obj_set_ext_click_area(s_entry, KISS_NARROW ? 0 : 20);
  lv_obj_add_flag(s_entry, LV_OBJ_FLAG_ADV_HITTEST);
  lv_obj_add_event_cb(s_entry, entry_hit_cb, LV_EVENT_HIT_TEST, NULL);
  lv_obj_add_event_cb(s_entry, entry_tap_cb, LV_EVENT_CLICKED, NULL);

  s_caret_obj = lv_obj_create(s_entry);
  lv_obj_remove_style_all(s_caret_obj);
  lv_obj_set_style_bg_opa(s_caret_obj, LV_OPA_COVER, 0);
  lv_obj_set_size(s_caret_obj, 2, 2);
  // The caret must never swallow a tap aimed at the character behind it
  lv_obj_clear_flag(s_caret_obj, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(s_caret_obj, LV_OBJ_FLAG_HIDDEN);

  s_count = lv_label_create(s_login);      // live length readout under the entry
  lv_label_set_text(s_count, "");
  lv_obj_set_style_text_color(s_count, MUT_COL, 0);
  lv_obj_set_style_text_font(s_count, wt_font14(), 0);
#if KISS_NARROW
  lv_obj_set_pos(s_count, SX(48), COUNT_Y);   // hdr_fit moves it
#else
  lv_obj_set_pos(s_count, SX(48), SY(132));
#endif

  s_meter = lv_label_create(s_login);      // WEAK/FAIR/STRONG (setup mode only)
  lv_label_set_text(s_meter, "");
  lv_obj_set_style_text_font(s_meter, wt_font14(), 0);
  lv_obj_set_style_text_letter_space(s_meter, 2, 0);
#if KISS_NARROW
  lv_obj_set_pos(s_meter, SX(660), COUNT_Y);  // hdr_fit right-aligns it
#else
  lv_obj_set_pos(s_meter, SX(660), SY(132));
#endif

  s_pp_hint = lv_label_create(s_login);    // length-coaching hint (setup mode only)
  lv_label_set_text(s_pp_hint, "");
  lv_obj_set_style_text_font(s_pp_hint, wt_font14(), 0);
  lv_obj_set_style_text_color(s_pp_hint, MUT_COL, 0);
#if KISS_NARROW
  lv_obj_set_pos(s_pp_hint, SX(48), COUNT_Y);   // hdr_fit centres it in the gap
#else
  lv_obj_align(s_pp_hint, LV_ALIGN_TOP_MID, 0, SY(132));   // centered between count and meter
#endif
  // Declared font14, all three. This is one 132px line above a keyboard
  // carrying a character COUNTER, a strength WORD and a length hint -- three
  // readouts sharing a row, none of them a sentence, and the row cannot grow
  // without taking a key row with it.
  wt_tiny_ok(s_count); wt_tiny_ok(s_meter); wt_tiny_ok(s_pp_hint);
  entry_refresh();

  s_kb = lv_buttonmatrix_create(s_login);
  // a fresh keyboard always starts lowercase and unlocked: inheriting a CAPS
  // lock from a previous screen would silently change what gets typed
  s_caps_lock = false; s_one_shot = false; s_shift_t0 = 0; s_hold_lock_ok = false;
  kb_plane(s_kb, MAP_LOWER);
  lv_obj_set_size(s_kb, SCREEN_W, KISS_NARROW ? KB_H : SY(316));
  lv_obj_set_pos(s_kb, 0, KISS_NARROW ? KB_Y : SY(158));
  lv_obj_set_style_bg_color(s_kb, BG_COL, 0);
  lv_obj_set_style_border_width(s_kb, 0, 0);
#if KISS_NARROW
  lv_obj_set_style_pad_all(s_kb, KB_PAD, 0);
  lv_obj_set_style_pad_column(s_kb, KB_GAP_X, 0);   // see KB_GAP_X
  lv_obj_set_style_pad_row(s_kb, KB_GAP_Y, 0);
#else
  lv_obj_set_style_pad_all(s_kb, SX(6), 0);
  lv_obj_set_style_pad_gap(s_kb, 6, 0);
#endif
  // keys: big, dark, readable
  lv_obj_set_style_bg_color(s_kb, KEY_COL, LV_PART_ITEMS);
  lv_obj_set_style_bg_color(s_kb, KEYP_COL, LV_PART_ITEMS | LV_STATE_PRESSED);
  lv_obj_set_style_text_color(s_kb, INK_COL, LV_PART_ITEMS);
  lv_obj_set_style_text_font(s_kb, wt_font28(), LV_PART_ITEMS);
  lv_obj_set_style_shadow_width(s_kb, 0, LV_PART_ITEMS);
  lv_obj_set_style_radius(s_kb, SX(8), LV_PART_ITEMS);
  lv_obj_set_style_border_width(s_kb, 0, LV_PART_ITEMS);
  // bottom row: plane switch, CANCEL, wide space, OK
  lv_obj_set_style_bg_color(s_kb, wt_accent_bg(),
                            LV_PART_ITEMS | LV_STATE_CHECKED);
  lv_obj_add_event_cb(s_kb, kb_cb, LV_EVENT_VALUE_CHANGED, NULL);
  lv_obj_add_event_cb(s_kb, kb_long_cb, LV_EVENT_LONG_PRESSED, NULL);
  kiss_keys_attach(s_kb, true);
}

// The login keyboard, borrowed for a KEF backup password. create = invent one
// (meter, weak ack, typed twice); otherwise one entry. on_check runs on OK
// with the accepted password and answers 0 or -1 — on -1 the keyboard stays,
// shows one vague failure and lets the owner retype; on 0 the keyboard folds
// itself and THEN calls on_done, so the next screen never finds the login
// still standing. CANCEL folds and calls on_cancel. No wallet, no session,
// no fingerprint anywhere in this mode.
// The passphrase rehearsal borrows the same keyboard, and for the same reason
// the KEF password does: nothing is staged, nothing is derived into the
// session, and the caller's on_check is the only thing that decides. What it
// checks is kiss_session_prepare beside the live session, so a wrong answer
// keeps the keyboard up and changes nothing.
// Every borrowed keyboard opens through here. Refused while any login screen
// is up, and a refused open changes nothing: no mode flag and no ownership is
// set on somebody else's keyboard.
static void kef_pass_open(bool create, bool pass_mode, bool pin_mode,
                          bool session,
                          int (*on_check)(const char *pass, size_t len),
                          void (*on_done)(void), void (*on_cancel)(void))
{
  if (kiss_ui_active()) return;
  s_kef_mode = true;
  s_kef_pass = pass_mode;
  s_card_pin = pin_mode;
  s_session_flow = session;
  s_kef_create = create;
  s_kef_first_done = false;
  s_kef_first[0] = 0;
  s_kef_check_cb = on_check;
  s_kef_done_cb = on_done;
  s_kef_cancel_cb = on_cancel;
  kiss_login_open(NULL);
}

void kiss_ui_verify_pass_open(int (*on_check)(const char *pass, size_t len),
                              void (*on_done)(void), void (*on_cancel)(void))
{
  kef_pass_open(false, true, false, false, on_check, on_done, on_cancel);
}

void kiss_ui_card_pin_open(int (*on_check)(const char *pin, size_t len),
                           void (*on_done)(void), void (*on_cancel)(void))
{
  bool was_up = kiss_ui_active();
  kef_pass_open(false, false, true, false, on_check, on_done, on_cancel);
  if (!was_up && kiss_ui_active()) kb_plane(s_kb, MAP_SYM);
}

void kiss_ui_session_kef_pass_open(bool create,
                                   int (*on_check)(const char *pass, size_t len),
                                   void (*on_done)(void),
                                   void (*on_cancel)(void))
{
  kef_pass_open(create, false, false, true, on_check, on_done, on_cancel);
}

void kiss_ui_session_verify_pass_open(int (*on_check)(const char *pass,
                                                      size_t len),
                                      void (*on_done)(void),
                                      void (*on_cancel)(void))
{
  kef_pass_open(false, true, false, true, on_check, on_done, on_cancel);
}

void kiss_ui_kef_pass_open(bool create,
                           int (*on_check)(const char *pass, size_t len),
                           void (*on_done)(void), void (*on_cancel)(void))
{
  kef_pass_open(create, false, false, false, on_check, on_done, on_cancel);
}

// See kiss_ui.h. wipe_and_close is CANCEL's own teardown without the callback:
// the screen that would have received it is already gone. The passphrase
// intro and the STOP screen are not its to delete, so they go here.
//
// Only what a session opened: ADD A PASSPHRASE, or a keyboard borrowed
// through a kiss_ui_session_* opener. The login of a setup or a restore is
// never this function's, whatever is live when the lock comes: its teardown
// discards a staged seed.
void kiss_ui_session_close(void) {
  if (kiss_ui_recover_active()) return;
  if (!s_pass_later && !s_session_flow) return;
  if (s_pp_intro) { lv_obj_delete_async(s_pp_intro); s_pp_intro = NULL; }
  if (s_errscr)   { lv_obj_delete_async(s_errscr);   s_errscr = NULL; }
  s_setup_next_cb = NULL;
  s_unlocked_cb = NULL;
  wipe_and_close();
}

// ---- build identity (shared: Settings footer + wallet home corner) ----
// Honest about what this firmware is: version + commit, then the flash-
// encryption state read from the CHIP eFuse at runtime and the C6 radio
// reset pad read back from the GPIO, never assumed from the build. Bad
// states are amber WARNINGS; good states go calm. Dev builds carry a "dev"
// marker in amber (dev seed, no release hardening).
//
// Calm is LOCKED alone (kiss_seed_flash_lock_state): RELEASE-mode fuses AND
// secure boot. The three readers here used to ask the eFuse one question
// each, "is encryption on", which a rehearsal board answers yes to while it
// still takes any image over the cable -- so it wore the calm state the burn
// recipe tells the operator to wait for. One reader now, three states.
void kiss_build_id_restyle(lv_obj_t *version_label)
{
  if (!version_label) return;
#ifdef KISS_RELEASE
  bool locked = kiss_seed_flash_lock_state() == KISS_FLASH_LOCKED;
  lv_obj_set_style_text_color(version_label, locked ? MUT_COL : wt_accent(), 0);
#else
  lv_obj_set_style_text_color(version_label, wt_ink_for(WT_WARN), 0);
#endif
}

// Row pitch for the STACKED build identity: font14's line box is 19px, and 3
// of air is what keeps two rows reading as a block rather than as one
// squashed paragraph. Both rows together are 41px, which fits inside the
// action bar (398..480) with room above and below.
static int s_build_id_right;   // measured right edge, see kiss_build_id_right

#define BUILD_ID_ROW 22

// Gap between version and encryption when they share ONE row. Wider than a
// word space on purpose: these are two unrelated facts, not a sentence, and
// nothing may be drawn between them (a separator here would be a dash used as
// punctuation, which this codebase does not do).
#define BUILD_ID_GAP SX(28)

// Two callers, two shapes, and the shape belongs to the CALLER, not to this
// function's other argument. Settings stacks, because it has three facts to
// place beside a row of buttons. The home corner does not: it has two, an
// empty bottom edge to put them on, and stacking them there turned a quiet
// one line signature into a two line block wedged into the corner, which is
// what the device showed and what got this parameter written.
bool kiss_fp_card(lv_obj_t *parent, int y)
{
  uint8_t fp[4];
  kiss_ui_last_fp(fp);
  // kiss_fp_known and not a fresh test of the same bytes: this is the third
  // screen to need the question and the answer already had a name.
  if (!kiss_fp_known(fp)) return false;
  char id[16];
  snprintf(id, sizeof id, "%02X%02X%02X%02X", fp[0], fp[1], fp[2], fp[3]);
  // Boxless. The value card drew a panel and an edge around a caption in
  // font14 -- a box around fine print, the two shapes this look removes.
  // The same two facts now sit open on the glass: caption at the chrome
  // rung, code at the def rows' own mono28.
  const char *cap = tr(STR_L_FP_CAP);
  lv_obj_t *c = wt_lbl(parent, cap, SX(231), y, wt_chrome21(cap), wt_accent());
  lv_obj_add_flag(c, WT_FLAG_ACCENT);
  lv_obj_set_style_text_letter_space(c, 2, 0);
  lv_obj_set_width(c, SX(340));
  lv_obj_set_style_text_align(c, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_t *v = wt_lbl(parent, id, SX(231),
                       y + lv_font_get_line_height(wt_chrome21(cap)) + SY(6),
                       wt_font_mono28(), WT_INK);
  lv_obj_set_style_text_letter_space(v, 2, 0);
  lv_obj_set_width(v, SX(340));
  lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_CENTER, 0);
  return true;
}

// One fact in the build-identity block: "caption: STATE". When the state is
// the BAD one it wears the mark and the amber and the caption stays in the
// corner's own mut -- amber is a MARK colour, and a one word status is exactly
// what a mark is for. When the condition is satisfied there is no colour at
// all, because that is not news.
//
// All three facts through one helper. Encryption was split this way on its own
// and radio and randomness were left painting the WHOLE label the accent, so a
// single line in the corner of Settings carried two grammars for three facts
// of the same kind.
static void build_id_fact(lv_obj_t *l, const char *cap, const char *state,
                          bool ok)
{
  lv_label_set_recolor(l, true);
  if (ok) lv_label_set_text_fmt(l, "%s: %s", cap, state);
  else    lv_label_set_text_fmt(l, "#F2B84B " LV_SYMBOL_WARNING "# %s: "
                                   "#F2B84B %s#", cap, state);
  lv_obj_set_style_text_color(l, MUT_COL, 0);
}

lv_obj_t *kiss_build_id_make(lv_obj_t *parent, int x, int y, bool with_radio,
                               bool stacked)
{
  return kiss_build_id_make_at(parent, x, y, with_radio, stacked, true);
}

// `with_version` is what HOME asks for and nothing else does. The version was
// permanent chrome in that corner, at the size this device keeps for marks,
// on a screen where it can be acted on by nobody: SETTINGS > DEVICE names it
// on the FIRMWARE row AND again on THIS DEVICE, both at a rung an owner can
// read. The bench asked for it gone.
//
// What stays there is encryption, and only while it is OFF -- a satisfied
// condition is not news -- so the corner is empty on a device with nothing to
// say. It also stops being font14: a state an owner is meant to notice is not
// a mark, whatever corner it sits in.
lv_obj_t *kiss_build_id_make_at(lv_obj_t *parent, int x, int y,
                                bool with_radio, bool stacked,
                                bool with_version)
{
  int lock = kiss_seed_flash_lock_state();
  bool radio_held = true;                // sim: no radio hardware exists
#ifndef SIMULATOR
  radio_held = radio_is_held();
#endif
  // The corner keeps font14 where the VERSION is in it -- that block is a
  // diagnostic read once by somebody who already knows what a C6 is. Without
  // the version it is one state an owner reads, and it takes font23.
  const lv_font_t *f = with_version ? wt_font14() : wt_font23();
  lv_obj_t *v = NULL;
  if (with_version) {
    v = lv_label_create(parent);
    lv_obj_set_style_text_font(v, f, 0);
    lv_obj_set_pos(v, x, y);
#ifdef KISS_RELEASE
    lv_label_set_text_fmt(v, "KISS %s (%s)", kiss_fw_shown_version(), KISS_COMMIT_STR);
#else
    lv_label_set_text_fmt(v, "KISS %s dev (%s)", kiss_fw_shown_version(), KISS_COMMIT_STR);
#endif
    kiss_build_id_restyle(v);
  }
  lv_obj_t *w = lv_label_create(parent);
  lv_obj_set_style_text_font(w, f, 0);
  // The word in full. It was abbreviated to "enc" back when the commit came
  // from `git describe` and this line ran the width of the panel -- but that
  // was the commit's fault, and shortening the one word a reader actually
  // needs was the wrong half to cut. A bare short hash left the room.
  //
  // Stays ASCII on purpose: a glyph missing from the generated font draws an
  // empty placeholder box, and this line is the wrong place to spend a "." or
  // an em dash on the chance one is missing.
  // Stacked, this used to run version, encryption and radio end to end, which
  // made it as wide as the panel and pushed it into the strip UNDER the action
  // row, the only place a 450px line still fitted. In two rows it is ~215px and
  // sits in the action bar's own empty left half instead, beside the buttons
  // rather than beneath them.
  //
  // The version gets the top row to ITSELF, because it is the field that grows:
  // a longer version string or a dirty commit suffix extends row one and leaves
  // the status facts below exactly where they were. On one row that argument
  // does not apply, since there is nothing under them to push.
  // The STATE carries the amber, and it brings a mark with it. The whole line
  // used to turn the accent when encryption was off, which is the amber rule
  // applied too literally: that rule moves amber off SENTENCES, and "OFF" is
  // not a sentence, it is a one word status exactly like the network badge
  // above it. Painting the caption as well made the fact louder than the
  // version beside it while saying nothing a reader could act on.
  //
  // So: caption in the corner's own mut, glyph and state in amber, and nothing
  // at all when it is ON -- a satisfied condition is not news. Recoloured
  // rather than split into three labels, the same answer wt_state_chip reached,
  // so the line stays ONE object with the words still in its raw text.
  build_id_fact(w, "encryption", lock ? "ON" : "OFF",
                lock == KISS_FLASH_LOCKED);
  if (stacked) {
    // Row two, and the version keeps row one to ITSELF. Encryption was tried up
    // there beside it and the gate caught what the arithmetic missed: a DEV
    // version prints "KISS 0.1.0-beta7 dev (local)", which pushes encryption
    // right far enough to land on the theme name at y=412. A release version is
    // shorter and would have fitted, which is the worst kind of pass.
    //
    // The version is the field that grows, so nothing shares its row.
    lv_obj_set_pos(w, x, y + BUILD_ID_ROW);
  } else if (v) {
    lv_obj_update_layout(v);
    lv_obj_set_pos(w, x + lv_obj_get_width(v) + BUILD_ID_GAP, y);
  } else {
    lv_obj_set_pos(w, x, y);      // no version to sit beside
  }

  // The C6 radio readback is a diagnostic for people who already know what a
  // C6 is. It earns its place in Settings, not in the corner of the home
  // screen where it was permanent chrome nobody could act on.
  // Right edge of row two, measured, so the block below can take the max of the
  // two rows rather than assuming which one won.
  int facts_right = 0;
  if (with_radio) {
    lv_obj_t *r = lv_label_create(parent);
    lv_obj_set_style_text_font(r, wt_font14(), 0);
    build_id_fact(r, "radio", radio_held ? "HELD" : "NOT HELD", radio_held);
    // Shares its row with encryption, and follows its MEASURED width: the word
    // is ON or OFF and the translation of neither is fixed, so the gap is added
    // to what encryption actually rendered rather than to a guess about it.
    lv_obj_update_layout(w);
    lv_obj_set_pos(r, lv_obj_get_x(w) + lv_obj_get_width(w) + SX(24),
                   lv_obj_get_y(w));

    // Third fact on the same row: whether the chip's RNG has a physical noise
    // source behind it (kiss_crypto.h). It is stated rather than tested
    // because no test can tell a seeded PRNG from a TRNG -- a self test that
    // generates seeds and counts collisions passes cleanly on a board whose
    // source was switched off, which is precisely the state this firmware
    // shipped in until it was turned on at boot. Provenance is the only
    // answerable question, so provenance is what the line reports.
    //
    // OFF is amber for the same reason encryption OFF is: it does not mean the
    // seed is weak (that is a fold of camera, chip and taps, so a dead source
    // costs a source), it means the SD backup key has one source and that one
    // is not what it claims. Follows radio's measured width, same as above.
    lv_obj_t *n = lv_label_create(parent);
    lv_obj_set_style_text_font(n, wt_font14(), 0);
    // "randomness", not "RNG" or "TRNG": the two facts beside it are named in
    // words a reader can look up, and the acronym buys nothing an owner can
    // act on. NOISE says where the numbers come from, which is the whole
    // claim. The bad state is NO SOURCE rather than OFF or NONE, because
    // neither of those is true -- numbers still come out, they just have
    // nothing physical behind them, and that is the sentence to render.
    // Two legs, named, because the seed folds two independent physical
    // sources and a footer that says only NOISE describes the one that can
    // fail. TIMING is the board's own delays (kiss_jitter): a different
    // circuit from the chip's noise, which is the whole reason it is folded.
    // It needs no switch and cannot be off, so it has no bad state to report.
    bool noise = kiss_trng_live();
    build_id_fact(n, "randomness", noise ? "NOISE + TIMING" : "NO SOURCE",
                  noise);
    // Beside radio, on row two, stacked or not. It used to take a third row of
    // its own on the grounds that three facts end to end reach x=443 and read
    // as a caption under the colour picker rather than a line of this block.
    // They never overlapped anything -- that was an aesthetic call, and the
    // owner has made the opposite one: two rows of small print in the corner of
    // Settings beat three.
    lv_obj_update_layout(r);
    lv_obj_set_pos(n, lv_obj_get_x(r) + lv_obj_get_width(r) + SX(24),
                   lv_obj_get_y(r));
    wt_tiny_ok(r); wt_tiny_ok(n);
    lv_obj_update_layout(n);
    facts_right = lv_obj_get_x(n) + lv_obj_get_width(n);
  } else {
    (void)radio_held;
  }

  // Where this block actually ENDS, measured, for whatever sits beside it.
  //
  // The home's SD badge was pinned at a constant x=410 with a comment saying
  // the build line "ends around x=380". It does, in a dev build: "KISS 0.1.0
  // -beta7 dev (local)" plus "encryption: OFF" lands at 382. A RELEASE build
  // prints the commit instead -- "KISS 0.1.0-beta7 (58ae53d-dirty)" -- which
  // is four characters wider, and the badge came down on the F of OFF. The
  // version is the field that grows; anything to its right has to ask.
  // Declared font14. This block is a CORNER DIAGNOSTIC -- a build id, an
  // eFuse state, a radio state -- read once by somebody who already knows
  // what a C6 is, in the empty half of an action bar. It is the one place on
  // the device where small print is the right answer, and THIS DEVICE now
  // carries the same four facts as full size rows for everybody else.
  // TINY_OK only where the block IS the small-print diagnostic. At font23 it
  // is not, and marking it would excuse a size nothing chose.
  if (with_version) { wt_tiny_ok(v); wt_tiny_ok(w); }
  lv_obj_update_layout(w);
  s_build_id_right = lv_obj_get_x(w) + lv_obj_get_width(w);
  if (stacked) {
    // Stacked, row one is version + encryption and row two is radio +
    // randomness, so the block's right edge is whichever row won. w is the end
    // of row one; facts_right is the end of row two, or 0 when there is none.
    if (facts_right > s_build_id_right) s_build_id_right = facts_right;
  }

  return v ? v : w;
}

// The right edge of the row kiss_build_id_make last drew. Read it straight
// after building, before anything else lays out beside it.
int kiss_build_id_right(void) { return s_build_id_right; }

const char *kiss_build_commit(void)
{
#ifdef KISS_RELEASE
  return KISS_COMMIT_STR;
#else
  return KISS_COMMIT_STR " dev";
#endif
}

void kiss_build_id_facts(const char **ver, int *lock, bool *radio, bool *noise)
{
  static char v[64];
#ifdef KISS_RELEASE
  snprintf(v, sizeof v, "%s (%s)", kiss_fw_shown_version(), KISS_COMMIT_STR);
#else
  snprintf(v, sizeof v, "%s dev (%s)", kiss_fw_shown_version(), KISS_COMMIT_STR);
#endif
  if (ver) *ver = v;
  if (lock)  *lock = kiss_seed_flash_lock_state();
#ifdef SIMULATOR
  if (radio) *radio = true;          // sim: no radio hardware exists
#else
  if (radio) *radio = radio_is_held();
#endif
  if (noise) *noise = kiss_trng_live();
}

#ifndef ESP_PLATFORM
void kiss_ui_test_recover_screen(void) { s_recover_card = false; recover_screen(); }
void kiss_ui_test_recover_card_screen(void)
{
    s_recover_card = true;
    recover_screen();
}
void kiss_ui_test_recover_close(void)
{
    s_words_from_recov = false;
    s_recover_card = false;
    recover_close();
}
void kiss_ui_test_wayin_left_screen(void) { wayin_left_screen(); }
void kiss_ui_test_setup_fail_screen(bool saved)
{
    s_setup_mode = true;
    s_fail_saved = saved;
    setup_fail_screen(saved ? "session open" : "seed commit",
                      saved ? -1 : WSEED_ERR_ROLLBACK);
}
void kiss_ui_test_setup_fail_close(void) { setup_fail_dismiss_cb(NULL); }
void kiss_ui_test_wayin_left_close(void)
{
    if (s_wayinscr) { lv_obj_delete_async(s_wayinscr); s_wayinscr = NULL; }
}
bool kiss_ui_test_rendered_secret_empty(void)
{
    const char *entry = s_entry ? lv_label_get_text(s_entry) : NULL;
    const char *pop = s_pop_lbl ? lv_label_get_text(s_pop_lbl) : NULL;
    return (!entry || !*entry) && (!pop || !*pop);
}
#endif
