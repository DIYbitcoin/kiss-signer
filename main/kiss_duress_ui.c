// DECIDED: this family calls it the DECOY, not the spare. It was twelve
// strings of "spare" against four of "decoy", and "spare" reads as a BACKUP
// of the real keys -- which is the one thing it is not, and a dangerous thing
// for an owner to believe about keys they are about to hand over. See
// i18n/GLOSSARY.md. The key names still say SPARE; only what an owner reads
// changed.
//
// See kiss_duress_ui.h. The end of setup with a passphrase: on a new seed,
// three screens teach the two signers (what KISS opens, what the owner's word
// opens, put a little in the decoy, the passphrase is part of the keys), then
// the word is written. Nothing here can be skipped: an owner who chose a
// passphrase and leaves without a word has a cover that reaches nothing
// behind it.
//
// And the one time notice after an update from a build with the old swipe.
#include "kiss_duress_ui.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "kiss_duress.h"
#include "kiss_theme.h"
#include "kiss_ui.h"
#include "kiss_word_ui.h"
#include "i18n.h"

static lv_obj_t *s_scr;
static lv_obj_t *s_parent;
static void (*s_done)(void);

enum { ST_INTRO = 0, ST_FUND, ST_ACK, ST_NOTICE };
static int s_stage;

static void stage_show(int stage);
static void stage_build(int stage);

// A stage change must NOT build its screen inside the event callback that
// triggered it. LVGL keeps dispatching the in-flight press to whatever is now
// under the finger, so a screen created mid-event immediately receives the
// same release -- and because every screen here has an action in the same corner,
// one tap walked the entire chooser end to end. Deferring the build to
// lv_async_call ends the event pass first, which is the only reliable fix.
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
    if (s_pending >= 0) return;      // one transition per input event, never two
    s_pending = stage;
    lv_async_call(stage_async_cb, NULL);
}

// ---- screens -------------------------------------------------------------

static void close_all(void)
{
    if (s_scr) { lv_obj_delete_async(s_scr); s_scr = NULL; }
}

// The lock's close, kiss_fw_ui_close's shape: drop the screen AND the done
// callback. One caller of these screens is the last step of setup, with the
// staged seed live behind it -- a done fired by a teardown must never run.
void kiss_duress_ui_lock_close(void)
{
    s_done = NULL;
    s_pending = -1;
    close_all();
}

static void finish(void)
{
    void (*cb)(void) = s_done;
    s_done = NULL;
    s_pending = -1;                  // drop any queued build; we are leaving
    close_all();
    s_stage = ST_INTRO;
    if (cb) cb();
}

// Hand the display to the word screens: drop this screen first, then open
// them with OUR done callback, so they return to whoever opened setup rather
// than back into a stage that no longer exists.
static void to_word(void)
{
    void (*done)(void) = s_done;
    s_done = NULL;
    s_pending = -1;
    close_all();
    s_stage = ST_INTRO;
    kiss_word_ui_open_setup(s_parent, done);
}

static void next_cb(lv_event_t *e) { (void)e; stage_show(s_stage + 1); }

// The last teaching screen hands over to the word. Deferred like a stage, for
// the same reason: the word's first screen must not receive this release.
static void word_async_cb(void *ud) { (void)ud; to_word(); }
static void ack_cb(lv_event_t *e)
{
    (void)e;
    if (s_pending >= 0) return;
    s_pending = ST_ACK;              // holds off a second tap until it lands
    lv_async_call(word_async_cb, NULL);
}

static void notice_ok_cb(lv_event_t *e)
{
    (void)e;
    kiss_duress_notice_done();
    finish();
}

// ---- the teaching diagrams ------------------------------------------------
// A centred flex column to hang diagram rows off, because wt_diagram_row sizes
// itself to its content and a screen is not a flex container. Same shape as the
// asides in kiss_info.c; kept local because only this file stacks two rows.
static lv_obj_t *diagram_box(int y)
{
    lv_obj_t *col = lv_obj_create(s_scr);
    lv_obj_remove_style_all(col);
    lv_obj_set_pos(col, SX(48), y);
    lv_obj_set_width(col, SX(704));
    lv_obj_set_height(col, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(col, SY(12), 0);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);
    return col;
}

static void chip_icon(lv_obj_t *row, const char *icon, const char *txt,
                      bool accent)
{
    char buf[WT_ICON_TEXT_MAX];
    wt_icon_text(buf, sizeof buf, icon, txt);
    wt_chip(row, buf, accent);
}

// The two ways in, drawn: KISS opens the decoy, the owner's own word opens
// the real keys. The decoy is plain and the real one is accented, which is
// the same accent-is-the-outcome rule the fingerprint equation uses.
//
// KISS is not translated because it is not a word here, it is the four letters
// the finger draws. The word chip and both signer labels are.
static void diagram_two_ways(void)
{
    lv_obj_t *box = diagram_box(SY(112));

    lv_obj_t *r1 = wt_diagram_row(box);
    wt_chip(r1, "KISS", false);
    wt_diagram_op(r1, LV_SYMBOL_RIGHT);
    chip_icon(r1, WT_ICON_SECRET, tr(STR_D_SPARE), false);

    lv_obj_t *r2 = wt_diagram_row(box);
    chip_icon(r2, LV_SYMBOL_EDIT, tr(STR_WI_WORD_T), false);
    wt_diagram_op(r2, LV_SYMBOL_RIGHT);
    chip_icon(r2, WT_ICON_KEY, tr(STR_D_REAL), true);
}

static void stage_build(int stage)
{
    if (s_scr) { lv_obj_delete_async(s_scr); s_scr = NULL; }
    s_stage = stage;

    switch (stage) {
    case ST_INTRO: {
        s_scr = wt_screen(s_parent, tr(STR_GD_INTRO_T), tr(STR_GD_INTRO_S));
        wt_chrome_head(s_scr);
        diagram_two_ways();
        // The claim under the picture, as rows: what the decoy is, what the
        // word does, and the name for the whole idea.
        {
            wt_fact_t facts[3] = {
                { .cap = tr(STR_D_SPARE), .val = tr(STR_GD_INTRO_B),
                  .icon = WT_ICON_SECRET },
                { .cap = tr(STR_WI_WORD_T),
                  .val = tr(STR_I_WAYSIN_SHORT), .icon = LV_SYMBOL_EDIT },
                { .cap = tr(STR_G_TECHNICAL), .val = tr(STR_T_DECOY_TERM),
                  .icon = LV_SYMBOL_LIST },
            };
            wt_facts(s_scr, SY(232), facts, 3);
        }
        // "SET UP A DECOY", not OK: on a screen explaining a decoy, an OK
        // tells the owner nothing about what is about to happen.
        wt_arrow_action(s_scr, tr(STR_GD_SET_UP_SPARE), false, true, WT_ACT_X,
                        WT_ACTION_Y, SX(240), false, next_cb, NULL);
        break;
    }
    case ST_FUND: {
        s_scr = wt_screen(s_parent, tr(STR_GD_FUND_T), NULL);
        wt_chrome_head(s_scr);
        // The decoy has an identity of its own: a different keyset with a
        // different code. A reader who misses that will compare the decoy
        // against their paper and conclude the device is broken.
        lv_obj_t *row = wt_diagram_row(diagram_box(SY(112)));
        chip_icon(row, WT_ICON_SECRET, tr(STR_D_SPARE), false);
        wt_diagram_op(row, LV_SYMBOL_RIGHT);
        chip_icon(row, WT_ICON_KEY, tr(STR_D_OWN_FP), true);
        wt_body_para(s_scr, tr(STR_GD_FUND_B), SY(190));
        // The intro's action said DECOY because it opened this screen about
        // the decoy. This one leads to the real signer's word, so it names
        // the real one.
        wt_arrow_action(s_scr, tr(STR_GD_SET_UP_REAL), false, true, WT_ACT_X,
                        WT_ACTION_Y, SX(420), false, next_cb, NULL);
        break;
    }
    // The model, confirmed once, before the word is written: both signers are
    // the same seed words, and the passphrase is the only thing separating
    // them. An owner who has not understood that will fund the wrong one.
    case ST_ACK: {
        s_scr = wt_screen(s_parent, tr(STR_L_WARN_T), NULL);
        wt_chrome_head(s_scr);
        lv_obj_t *row = wt_diagram_row(diagram_box(SY(112)));
        chip_icon(row, WT_ICON_SECRET, tr(STR_D_SPARE), false);
        wt_diagram_op(row, "+");
        chip_icon(row, WT_ICON_LOCK, tr(STR_D_PASSPHRASE), false);
        wt_diagram_op(row, LV_SYMBOL_RIGHT);
        chip_icon(row, WT_ICON_KEY, tr(STR_D_REAL), true);

        wt_fact_t facts[2] = {
            { .cap = tr(STR_D_SPARE), .val = tr(STR_L_FP_NOTE_NOPASS),
              .icon = WT_ICON_SECRET,
              .icon_col = WT_WARN },
            { .cap = tr(STR_D_REAL), .val = tr(STR_I_RESTORE_VAL),
              .icon = WT_ICON_KEY },
        };
        wt_facts(s_scr, SY(208), facts, 2);

        lv_obj_t *ack = wt_word_action(s_scr, LV_SYMBOL_OK,
                                       tr(STR_C_I_UNDERSTAND), true,
                                       wt_accent(), true, ack_cb, NULL);
        lv_obj_align(ack, LV_ALIGN_TOP_RIGHT, -SX(48), WT_ACTION_Y + SY(6));
        break;
    }
    default: {
        // The update notice. The same on every device that had seed words,
        // in whichever signer opens first, so seeing it says nothing about
        // what is set.
        s_scr = wt_screen(s_parent, tr(STR_WI_NOTE_T), NULL);
        wt_chrome_head(s_scr);
        wt_body_para_to(s_scr, tr(STR_WI_NOTE_TAP_B), SY(110), SY(292));
        char where[96];
        snprintf(where, sizeof where, "%s / %s / %s", tr(STR_G_T),
                 tr(STR_I_TAB_SECURITY), tr(STR_WI_ROW));
        wt_value_card(s_scr, tr(STR_WI_WORD_T), where, SX(48), SY(298),
                      SX(704), false);
        wt_arrow_action(s_scr, tr(STR_C_OK), true, false, SX(552), WT_ACTION_Y,
                        SX(200), true, notice_ok_cb, NULL);
        break;
    }
    }
}

void kiss_duress_ui_open_setup(lv_obj_t *parent, bool teach,
                               void (*done_cb)(void))
{
    s_parent = parent ? parent : lv_screen_active();
    s_done = done_cb;
    s_pending = -1;
    if (teach) stage_show(ST_INTRO);
    else to_word();
}

void kiss_duress_ui_open_notice(lv_obj_t *parent, void (*done_cb)(void))
{
    s_parent = parent ? parent : lv_screen_active();
    s_done = done_cb;
    s_pending = -1;
    stage_show(ST_NOTICE);
}

bool kiss_duress_ui_active(void) { return s_scr != NULL || s_pending >= 0; }
