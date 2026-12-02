// See kiss_word_ui.h. Three acts: write it, write it again, slide to save.
//
// The field is BLANK: a word has nothing to be placed against, so this is as
// empty as the game screen the owner will write on later. What the owner
// rehearses here is exactly what has to work later: the shape of their own
// hand, twice.
//
// The second writing is not politeness. kiss_gword stores a picture of a
// movement, and the only question that matters is whether the owner can make
// the same picture again -- so the screen makes them prove it before anything
// is written to flash. A word that cannot survive being written twice in one
// sitting will not survive a cold morning in six months.
#include "kiss_word_ui.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "kiss_coverword.h"
#include "kiss_gword.h"
#include "kiss_seed.h"
#include "kiss_wipe.h"
#include "kiss_theme.h"
#include "i18n.h"

static lv_obj_t *s_scr;
static lv_obj_t *s_parent;
static void (*s_done)(void);

enum { ST_WRITE = 0, ST_AGAIN, ST_CONFIRM, ST_DONE, ST_FAIL };
static int s_stage;

static gw_template_t s_first;     // what they wrote the first time
// Setup: no way out until a word is saved. The owner chose a passphrase a
// moment ago, and without a word nothing on the cover reaches it.
static bool s_setup;

static void stage_show(int stage);
static void stage_build(int stage);

// Same reason as the duress wizard: never build a screen inside the event
// callback that asked for it, or LVGL hands the in-flight release to whatever
// is now under the finger and one tap walks two screens.
static int s_pending = -1;

static void stage_async_cb(void *ud)
{
    (void)ud;
    int st = s_pending;
    s_pending = -1;
    if (st >= 0) stage_build(st);
}

static void stage_show(int stage)
{
    if (s_pending >= 0) return;
    s_pending = stage;
    lv_async_call(stage_async_cb, NULL);
}

// ---- capture ---------------------------------------------------------------
// Sampled and decimated exactly like the game's sampler in main.c (the same
// touch reader, GW_STEP_X/Y), because
// what is rehearsed here has to be the same ink the game will read later.
// Both numbers come from kiss_gword.h now. They used to be written here, and
// unlock's were written in main.c, and they did not agree: see the note beside
// GW_MAX_PTS for the word that could be saved and could never open anything.
#define DPTS     GW_MAX_PTS
#define DSTROKES GW_MAX_STROKES
static int     s_dx[GW_MAX_PTS], s_dy[GW_MAX_PTS];
static uint8_t s_did[GW_MAX_PTS];  // stroke id per point, as the game keeps
static int     s_dn;
static int     s_strokes;          // strokes STORED, never more than DSTROKES
static int     s_strokes_seen;     // strokes DRAWN, including the ones dropped
static bool    s_down;

static lv_obj_t *s_canvas;
static lv_obj_t *s_hint;
static lv_obj_t *s_line[DSTROKES];
// One pool, not a rectangle. s_ink was [12][384] -- 36KB of static internal
// SRAM permanently reserved so that every stroke could be the longest stroke,
// on a device where the whole word is bounded by GW_MAX_PTS points anyway.
// One pool of that size with a per-stroke offset holds exactly the same
// drawings in 3KB.
//
// Safe with lv_line because points are only ever APPENDED to the current
// (last) stroke: lv_line_set_points stores the POINTER, not a copy, and no
// earlier stroke's slice ever moves. draw_reset is the one place that has to
// be careful -- see the note there.
static lv_point_precise_t s_ink[DPTS];
static int s_inkoff[DSTROKES];     // where each stroke starts in the pool
static int s_inkn[DSTROKES];       // and how many points it has

static void draw_reset(void)
{
    s_dn = 0;
    s_strokes = 0;
    s_strokes_seen = 0;
    s_down = false;
    for (int i = 0; i < DSTROKES; i++) {
        s_inkn[i] = 0;
        s_inkoff[i] = 0;
        // Point the line at the pool with a count of zero, do not merely
        // clear the counter. lv_line KEEPS the pointer it was given, and with
        // one shared pool a stale pointer aims at bytes the next stroke is
        // about to write -- a hidden line is not drawn, but anything that
        // measures it (LV_SIZE_CONTENT self-sizing) reads another stroke's
        // points. With the old per-stroke rows the stale pointer was
        // harmless, which is exactly why this is easy to miss.
        if (s_line[i]) {
            lv_line_set_points(s_line[i], s_ink, 0);
            lv_obj_add_flag(s_line[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    // The raw gesture is an unlock credential. It used to sit in .bss until
    // the next word overwrote it, which on a device that enrols once is
    // forever.
    kiss_wipe(s_ink, sizeof s_ink);
    kiss_wipe(s_dx, sizeof s_dx);
    kiss_wipe(s_dy, sizeof s_dy);
    kiss_wipe(s_did, sizeof s_did);
}

static void ink_add(int x, int y)
{
    int s = s_strokes - 1;
    if (s < 0 || s >= DSTROKES || !s_line[s]) return;
    // A new stroke starts where the previous one ended. Only the last stroke
    // ever grows, so no earlier slice can be disturbed by this.
    if (s_inkn[s] == 0)
        s_inkoff[s] = s > 0 ? s_inkoff[s - 1] + s_inkn[s - 1] : 0;
    int at = s_inkoff[s] + s_inkn[s];
    if (at >= DPTS) return;              // the whole word's point budget
    s_ink[at].x = x;
    s_ink[at].y = y;
    s_inkn[s]++;
    if (s_inkn[s] >= 2) {
        lv_line_set_points(s_line[s], &s_ink[s_inkoff[s]], s_inkn[s]);
        lv_obj_clear_flag(s_line[s], LV_OBJ_FLAG_HIDDEN);
    }
}

// Fed from the game tick (main.c), with the very sample the cover reads: the
// touch edge queue, every 16 ms, which never loses a lift. LVGL's pointer
// reads the panel only every 33 ms, so a quick lift between two letters could
// vanish here while the cover saw it, and the word, matched by its exact
// stroke count, would be saved and never open anything.
//
// A stroke starts only on the writing field, so a tap on DONE is not ink. The
// finger that opened a screen is ignored until it lifts.
static bool s_wait_up;

void kiss_word_ui_feed(bool pressed, int x, int y)
{
    if (!s_canvas || s_pending >= 0 ||
        (s_stage != ST_WRITE && s_stage != ST_AGAIN)) {
        s_down = false;
        return;
    }
    if (s_wait_up) {
        if (!pressed) s_wait_up = false;
        return;
    }
    if (!pressed) { s_down = false; return; }

    if (!s_down) {                       // a new stroke begins
        lv_area_t a;
        lv_obj_get_coords(s_canvas, &a);
        if (x < a.x1 || x > a.x2 || y < a.y1 || y > a.y2) {
            s_wait_up = true;            // not on the field: not ink
            return;
        }
        s_down = true;
        s_strokes_seen++;
        if (s_strokes < DSTROKES) s_strokes++;
    }
    // Past the stroke budget nothing more is kept, and DONE refuses the word
    // (s_strokes_seen): the cover reads the word as its last strokes, all of
    // them, so a word longer than the template holds could never open it.
    if (s_strokes_seen > DSTROKES) return;
    if (s_dn >= DPTS) return;
    if (s_dn == 0 || s_did[s_dn - 1] != (uint8_t)s_strokes ||
        LV_ABS(x - s_dx[s_dn - 1]) >= GW_STEP_X ||
        LV_ABS(y - s_dy[s_dn - 1]) >= GW_STEP_Y) {
        s_dx[s_dn] = x;
        s_dy[s_dn] = y;
        s_did[s_dn] = (uint8_t)s_strokes;
        s_dn++;
        ink_add(x, y);
    }
}

// ---- screens ---------------------------------------------------------------

static void close_all(void)
{
    if (s_scr) { lv_obj_delete_async(s_scr); s_scr = NULL; }
    s_canvas = s_hint = NULL;
    for (int i = 0; i < DSTROKES; i++) s_line[i] = NULL;
    kiss_wipe(s_ink, sizeof s_ink);
    kiss_wipe(s_dx, sizeof s_dx);
    kiss_wipe(s_dy, sizeof s_dy);
    kiss_wipe(s_did, sizeof s_did);
}

// The lock's close: the screen goes and the pending done callback goes with
// it. Modeled on kiss_fw_ui_close -- an idle expiry is the lock taking the
// screen away, not a return from it, and a done fired by a teardown is how a
// locked device once rebuilt Settings with RECOVERY WORDS one row in.
void kiss_word_ui_lock_close(void)
{
    s_done = NULL;
    s_pending = -1;
    close_all();
}

static void finish(void)
{
    close_all();
    void (*cb)(void) = s_done;
    s_done = NULL;
    if (cb) cb();
}

static void cancel_cb(lv_event_t *e) { (void)e; finish(); }

// Write it, then READ IT BACK. gw_stored_set returns 0 only once the write is
// committed, and both callers here threw that away: a full NVS partition, a bad
// sector or a cut between set and commit ended on a screen saying the change had
// been made. That is the one failure an owner cannot see for themselves -- the
// device keeps working, on the OLD word, until the day they need the new one.
//
// The read-back is what makes this worth doing. A return code says the write was
// accepted; only reading the slot says what is in it.
static bool store_word(const gw_template_t *t)
{
    // Only where the mode is known to keep the words, in flash or on a card:
    // AMNESIC keeps nothing and its cover never reads a word, and a mode that
    // will not read may be AMNESIC underneath.
    const int mode = kiss_seed_mode();
    if (mode != WSEED_MODE_KEEP && mode != WSEED_MODE_SD)
        return false;
    if (gw_stored_set(t) != 0)
        return false;
    gw_template_t back;
    return gw_stored_get(&back) && memcmp(&back, t, sizeof back) == 0;
}

static void say(const char *msg)
{
    if (!s_hint) return;
    lv_label_set_text(s_hint, msg);
    lv_obj_clear_flag(s_hint, LV_OBJ_FLAG_HIDDEN);
}

// Why a writing cannot be a word, said in one line, or 0 when it can. Both
// writings are asked: the second is what proves the owner can draw it, so it
// has to pass what the cover will hold it to as well. A writing that filled
// every point slot has strokes the template never saw, and the cover would
// count them, so it is refused as too long.
// The cover has to tell the word from KISS and from a tap that starts the
// game, so anything it could mistake for either is refused here, by the same
// readers the cover runs.
static uint16_t refusal(gw_template_t *t)
{
    if (s_strokes_seen > DSTROKES || s_dn >= DPTS) return STR_WI_REF_LONG;
    switch (cw_word_check(s_dx, s_dy, s_did, s_dn, t)) {
    case CW_WORD_KISS:     return STR_WI_REF_KISS;
    case CW_WORD_TOO_LONG: return STR_WI_REF_LONG;
    case CW_WORD_TAP:      return STR_WI_REF_TAP;
    // Too small or too short to be anybody's word. Say the one thing that
    // fixes it rather than "invalid": on a panel this size, every draw
    // rejected here was rejected for being small.
    case CW_WORD_SMALL:    return STR_GD_WORD_SMALL;
    default:               return 0;
    }
}

static void done_cb(lv_event_t *e)
{
    (void)e;
    gw_template_t t;
    const uint16_t why = refusal(&t);
    if (why) {
        draw_reset();
        say(tr(why));
        return;
    }
    if (s_stage == ST_WRITE) {
        s_first = t;
        stage_show(ST_AGAIN);
        return;
    }
    if (!gw_matches(&s_first, &t)) {
        // Stay on this screen and let them write again. Sending them back to
        // the first would throw away a word they may well be able to reproduce
        // -- and it is the SECOND writing that is usually the sloppy one.
        draw_reset();
        say(tr(STR_GD_DRAW_BAD_T));
        return;
    }
    stage_show(ST_CONFIRM);
}

static void save_cb(void *ud)
{
    (void)ud;
    // Only here, with the word written twice and matched, does anything
    // persist. Everything before this is undone by walking away.
    stage_show(store_word(&s_first) ? ST_DONE : ST_FAIL);
}

static void write_screen(bool again)
{
    s_scr = wt_screen(s_parent,
                      tr(again ? STR_GD_DRAW_AGAIN_T : STR_WI_WORD_T),
                      tr(again ? STR_GD_WORD_AGAIN_S : STR_GD_WORD_S));
    wt_chrome_head(s_scr);

    for (int i = 0; i < DSTROKES; i++) {
        s_line[i] = lv_line_create(s_scr);
        lv_obj_set_pos(s_line[i], 0, 0);
        lv_obj_set_style_line_color(s_line[i], wt_accent(), 0);
        lv_obj_set_style_line_width(s_line[i], 5, 0);
        lv_obj_set_style_line_rounded(s_line[i], true, 0);
        lv_obj_add_flag(s_line[i], LV_OBJ_FLAG_HIDDEN);
    }

    // On the 3.5in the scaled 240 put "write it bigger" 3 px under the floor.
    s_hint = wt_lbl(s_scr, "", SX(48),
                    KISS_NARROW ? WT_CONTENT_BOTTOM - 4
                                  - lv_font_get_line_height(wt_font23())
                                : SY(360),
                    wt_font23(), wt_accent());
    lv_obj_add_flag(s_hint, LV_OBJ_FLAG_HIDDEN);

    // A transparent catcher over the writing field. Deliberately blank: a word
    // has nothing to be placed against, so this is as empty as the game screen
    // the owner will write on later.
    s_canvas = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_canvas);
    lv_obj_set_pos(s_canvas, 0, SY(110));
    lv_obj_set_size(s_canvas, SCREEN_W, SY(240));
    // Clickable so a press here goes nowhere else; the ink itself comes from
    // kiss_word_ui_feed.
    lv_obj_add_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_canvas, LV_OBJ_FLAG_SCROLLABLE);
    s_wait_up = true;

    // DONE, because a written word has no other end. One mark ends when the
    // finger lifts; a word of several letters does not, and guessing at it with
    // a timer would either cut people off mid-word or make them wait.
    // CANCEL takes the corner with every other way out, DONE the action slot
    // at 48. Setup has no CANCEL: see s_setup.
    if (!s_setup)
        wt_arrow_action(s_scr, tr(STR_C_CANCEL), true, false, WT_BACK_X,
                        WT_ACTION_Y, SX(140), true, cancel_cb, NULL);
    wt_arrow_action(s_scr, tr(STR_GD_WORD_DONE), false, true, WT_ACT_X,
                    WT_ACTION_Y, SX(260), false, done_cb, NULL);
    draw_reset();
}

// What the word does, as two rows, on the confirm and the done screen alike.
// The same in both signers and whatever was set before: nothing here says
// which signer the word opens, because Settings reaches these screens from
// either one.
static void word_facts(int y, bool done)
{
    // Saved, the first fact is how to use it: the tap after the word is new
    // to everyone, and this is the screen the owner reads it on.
    wt_fact_t facts[2] = {
        { .cap = tr(done ? STR_WI_OPEN_H : STR_WI_C1_H),
          .val = tr(done ? STR_WI_OPEN_V : STR_WI_C1_B),
          .icon = LV_SYMBOL_EDIT },
        { .cap = tr(STR_GD_WORD_C_W2_H), .val = tr(STR_WI_C2_B),
          .icon = LV_SYMBOL_WARNING, .icon_col = WT_WARN },
    };
    wt_facts(s_scr, y, facts, 2);
}

// The stop screen. Everything this changes is said before it is slid, and
// slid rather than tapped, like every other control here that walking back
// cannot undo.
static void confirm_screen(void)
{
    s_scr = wt_screen(s_parent, tr(STR_WI_SAVE_T), NULL);
    wt_chrome_head(s_scr);
    word_facts(SY(130), false);
    if (!s_setup)
        wt_arrow_action(s_scr, tr(STR_C_CANCEL), true, false, WT_EXIT_X,
                        WT_ACTION_Y, SX(140), true, cancel_cb, NULL);
    wt_slide_rule_c(s_scr, tr(STR_WI_HOLD), tr(STR_G_FW_KEEP_HOLDING),
                    WT_ACT_X, WT_ACTION_Y_SLIDE, SX(330), WT_STOP_INK, WT_STOP,
                    save_cb, NULL);
}

// The write did not take.
//
// The obvious borrow was the stroke wizard's rejection -- THAT WAS NOT IT, "try
// the stroke again, or go back and pick a different one" -- and rendering it
// killed it. Every word of that blames the owner for a draw they made
// correctly, on a screen that exists because the DEVICE refused a write. The
// storage failure's copy is the honest one: it names no culprit and its whole
// content is the fact that matters, which is that nothing changed.
//
// "Nothing moved" is the whole content. No new key: this is a rare hardware
// fault, and a screen an owner may never see is a poor reason to spend 21
// locales. In setup, OK goes back to writing: leaving would put the owner on
// a signer whose cover reaches nothing behind their passphrase.
static void again_cb(lv_event_t *e) { (void)e; stage_show(ST_WRITE); }

static void fail_screen(void)
{
    s_scr = wt_screen(s_parent, tr(STR_C_TRY_AGAIN), NULL);
    wt_chrome_head(s_scr);
    wt_body_para(s_scr, tr(STR_G_STORAGE_FAIL_GENERIC_B), SY(150));
    wt_arrow_action(s_scr, tr(STR_C_OK), true, false, SX(552), WT_ACTION_Y, SX(200),
                    true, s_setup ? again_cb : cancel_cb, NULL);
}

// One done screen, the same in both signers.
static void done_screen(void)
{
    s_scr = wt_screen(s_parent, tr(STR_WI_DONE_T), NULL);
    wt_chrome_head(s_scr);
    word_facts(SY(130), true);
    // The corner, not centred at 300: one action, and it is the way out.
    wt_arrow_action(s_scr, tr(STR_C_OK), true, false, SX(552), WT_ACTION_Y, SX(200),
                    true, cancel_cb, NULL);
}

static void stage_build(int stage)
{
    close_all();
    s_stage = stage;
    switch (stage) {
    case ST_WRITE:   write_screen(false); break;
    case ST_AGAIN:   write_screen(true);  break;
    case ST_CONFIRM: confirm_screen();    break;
    case ST_DONE:    done_screen();       break;
    case ST_FAIL:    fail_screen();       break;
    default:         break;               // no such stage: leave the screen closed
    }
}

static void open_word(lv_obj_t *parent, void (*done_cb2)(void), bool setup)
{
    s_parent = parent ? parent : lv_screen_active();
    s_done = done_cb2;
    s_pending = -1;
    s_setup = setup;
    memset(&s_first, 0, sizeof s_first);
    stage_show(ST_WRITE);
}

void kiss_word_ui_open(lv_obj_t *parent, void (*done_cb2)(void))
{
    open_word(parent, done_cb2, false);
}

void kiss_word_ui_open_setup(lv_obj_t *parent, void (*done_cb2)(void))
{
    open_word(parent, done_cb2, true);
}

bool kiss_word_ui_active(void) { return s_scr != NULL || s_pending >= 0; }
