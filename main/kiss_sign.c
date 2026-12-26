// Steps 5+6: Sign. Get a PSBT by QR scan (static / pMofN / animated BC-UR) or
// from the SD card, show the spec's verify screen (status light, every output
// with change re-derived ON THIS DEVICE, fee three ways, network/RBF/locktime),
// then hold-to-sign. Signed PSBT goes back the way it came: SD file in ->
// <name>-signed.psbt on the card; QR in -> animated QR out.
// Compiled in BOTH device and sim builds; the sim stubs kiss_psbt_* in sim_main.c.
#include "kiss_sign.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "i18n.h"
#include "platform_sd.h"
#include "qr_transport.h"
#include <ctype.h>

#include "kiss_crypto.h"
#include "kiss_ecash_ui.h"
#include "kiss_msg_ui.h"
#include "kiss_psbt.h"
#include "kiss_cardtask.h"   // a Satochip card signs on its own task
#include "kiss_scan.h"
#include "kiss_theme.h"
#include "kiss_wipe.h"
#include "kiss_settings.h"   // the unit preference, written where it is changed
#include "kiss_terms.h"      // the ten cards, and this page's three of them
#include "kiss_ui.h"   // kiss_ui_last_fp: the SIGNING AS fingerprint
#include "kiss_usage.h"   // reuse guard: mark receive indexes used on sign
#include "kiss_payee.h"   // ...and the destinations this wallet has paid

#define BG_COL   WT_BG
#define INK_COL  WT_INK
#define MUT_COL  WT_MUT
#define KEY_COL  WT_KEY
#define OK_COL   WT_OK    // status light: label + shape + color,
#define WARN_COL WT_WARN  // never color alone (spec)
#define STOP_COL WT_STOP

// Why this file logs at all: a refused PSBT used to say one translated
// sentence on the glass and nothing anywhere else. kiss_psbt.c is
// deliberately LVGL- and IDF-free (it feeds the desktop test runner and the
// fuzzer) so it cannot log, and this file had no logging either -- which meant
// the only way to find out WHY a transaction was rejected was to get the file
// off the coordinator and parse it on a laptop. That is a terrible loop when
// the whole point of the device is that it works over QR with no cable.
//
// So the one boundary that sees both the bytes and the verdict says so out
// loud. Sizes and reasons only: never the PSBT itself, and never anything
// derived from the seed.
#ifdef ESP_PLATFORM
#include "esp_log.h"
#define SIGN_LOG(...) ESP_LOGI("sign", __VA_ARGS__)
#else
#define SIGN_LOG(...) ((void)0)
#endif

static void log_summary(const char *src);   // defined beside the QR path below

// Field-debug escape hatch: dump the received PSBT as hex so it can be pulled
// off the serial line and parsed on a host with tools/psbt_fields.py. Exists
// because "what did the coordinator ACTUALLY send" is otherwise unanswerable
// without asking the user to export a file, which defeats the point of a
// device whose whole workflow is QR.
//
// OFF by default and must stay that way: an unsigned PSBT is not a secret, but
// it is the user's financial history -- amounts, addresses, counterparties --
// and none of that belongs on a debug line by accident. Turn it on for one
// build, read the log, turn it off.
//   idf.py -B build-disp build -DKISS_PSBT_DUMP=1
#if defined(ESP_PLATFORM) && defined(KISS_PSBT_DUMP)
static void log_psbt_hex(const uint8_t *b, size_t n)
{
    static const char H[] = "0123456789abcdef";
    char line[129];                                   // 64 bytes a line
    SIGN_LOG("PSBT DUMP BEGIN %u bytes", (unsigned)n);
    for (size_t off = 0; off < n; off += 64) {
        size_t k = n - off < 64 ? n - off : 64;
        for (size_t i = 0; i < k; i++) {
            line[i * 2]     = H[b[off + i] >> 4];
            line[i * 2 + 1] = H[b[off + i] & 0x0F];
        }
        line[k * 2] = 0;
        SIGN_LOG("PSBT %04u %s", (unsigned)off, line);
    }
    SIGN_LOG("PSBT DUMP END");
}
#else
#define log_psbt_hex(b, n) ((void)0)
#endif

// HOLD TO SIGN ignores presses for this long after I UNDERSTAND was tapped.
// The redraw moved I UNDERSTAND into the caution row, so the two no longer
// overlap in x and this is no longer the only thing standing between a double
// tap and a signature nobody read. It stays because the repaint still swaps
// what is under the finger, and 500ms is the cost of nothing: the finger has to
// travel from the row to the action bar and the screen has to repaint first.
#define SIGN_ARM_MS 500
// 24, up from 8: signing writes a -signed sibling next to every file, so a card
// with a handful of transactions crossed 8 in one session. The list scrolls, so
// the cap is only the buffer bound (24 x 64 = 1.5 KB static), and past it the
// screen now says so instead of showing a shorter card than the one in the slot.
#define MAX_FILES 24
// Set from the card each time the list is built: s_sig[i] means s_files[i]
// already has a signature beside it, s_nsig is how many signed outputs the whole
// card holds (which is what REMOVE SIGNED is gated on and counts down).
static uint8_t s_sig[MAX_FILES];
static int     s_nsig;
static bool    s_cur_signed;      // ... for the one the owner then opened
#define SHOW_OUTS 3

enum { SRC_SD = 0, SRC_QR = 1 };

static lv_obj_t *s_scr;
static lv_obj_t *s_sign_lbl;
// The graph, its left caption, and the eyebrow that appears over the output
// side while the key is working. Held so the signing state can reach them
// without rebuilding the screen: a repaint here would tear down the arc
// mid-sweep and restart the hold the owner is in the middle of.
static lv_obj_t *s_graph, *s_graph_cap, *s_locked;
static int s_coins_chip_x = 24;   // measured off the caption; see verify_screen
// What the caption says at rest. It is a formatted count, so a hold that is let
// go has to put back a string rather than a key -- and the buffer it was built
// in is a local that went out of scope the moment the screen was drawn.
//
// Sized to that local, not to what English needs. At 64 the device compiler
// refused it outright: S_BUNDLE_IN_FMT runs to 160 bytes formatted, Cyrillic
// and CJK are 2 and 3 bytes a character, and the copy below is a byte copy --
// so a caption too long would have come back from an abandoned hold cut mid
// codepoint. The desktop build never said a word.
static char s_graph_cap_rest[160];
// The graph caption reserved only SIGNED, not ALL n COINS SIGNED (3.5in only).
static bool s_cap_short;
// DETAILS and BACK, NULL terminated, so the signing state can stand them down
// without knowing what else is on the row.
static lv_obj_t *s_inert[3];
static char s_files[MAX_FILES][SD_NAME_LEN];
static char s_cur[SD_NAME_LEN];
static wpsbt_summary_t s_sum;

// The words a share only pass of a shared silent payment send says instead of
// the signing ones. That pass releases this signer's share and signs nothing
// (kiss_psbt_share), so no screen of it may say SIGN, SIGNING or SIGNED. Every
// other PSBT reads the strings it always read.
static const char *sg_word(int id)
{
    if (s_sum.share_only) {
        if (id == STR_S_SIGNED_T)     return tr(STR_S_SHARE_T);
        if (id == STR_S_SIGNING)      return tr(STR_S_SHARING);
        if (id == STR_S_HOLD_TO_SIGN) return tr(STR_S_HOLD_TO_SHARE);
        if (id == STR_S_QR_SUB)       return tr(STR_S_QR_SUB_SHARE);
        if (id == STR_S_SD_NEXT)      return tr(STR_S_SD_NEXT_SHARE);
    }
    return tr(id);
}
static bool s_ack;                      // every caution acknowledged? (gates hold-to-sign)
static uint16_t s_ack_flags;            // WHICH ones, so each row answers for itself
static uint32_t s_ack_t0;               // when, for SIGN_ARM_MS below
// Has the recipient list been read to its end? Only ever consulted when the
// list actually has something below the fold; set true immediately when it
// does not, so the common single-recipient transaction gates on nothing.
static bool s_recip_seen;
// Which output page the graph is on. It has to survive repaint_verify(), which
// rebuilds the graph from scratch on every acknowledgement and on the gate
// itself -- without this a swipe to page 3 would show page 1 again the moment
// the slider armed.
static uint8_t s_out_page;
// The page counter on the graph's caption line, kept so a page turn can update
// it without rebuilding the screen under the finger that turned it.
static lv_obj_t *s_page_lbl;
// Is the single recipient's address shown whole? Folded by default; the
// toggle under it opens the rest. Per PSBT, not per session -- it resets
// wherever s_recip_seen resets, so a new file is always met folded.
#ifndef ESP_PLATFORM
// Walk only. The difference between an armed HOLD TO SIGN and an inert one is
// a colour, and the walk cannot read a colour -- so without this the gate
// below could be deleted and every frame would still compare equal.
static bool s_armed;
bool kiss_sign_test_armed(void) { return s_armed; }
// Also walk only. An abandoned hold has to put the screen back, and most of
// what it puts back is colour: strands to WT_MUT, output rows up, the dot to
// its resting radius. A frame comparison cannot see any of it. The padlock is
// the one piece that is an object rather than a shade, so it stands in for the
// rest -- if the retract ever stops running, this is what says so.
bool kiss_sign_test_locked(void) { return s_locked != NULL; }
#endif
static uint8_t s_in[QRT_MAX_PSBT], s_out[QRT_MAX_SIGNED_PSBT];
static lv_obj_t *s_parent;             // where this flow's screens are built
static int s_src;                      // SRC_SD / SRC_QR: where the PSBT came from
static int s_qr_fmt;                   // QRT_FMT_* the scan arrived in
static qrt_encoder_t *s_qenc;          // QR-out encoder (animated signed PSBT)
static lv_timer_t *s_qr_tmr;
static lv_obj_t *s_qr_img, *s_part_lbl;
static int s_part_i;
static bool s_qr_ez;                   // easy-scan mode: sparser QRs, slower loop
static bool s_qr_ur_text;              // larger UR fragments in the fixed profile grid
static size_t s_out_len;               // signed PSBT length (easy-scan re-encodes)
// The EASY SCAN row: the box a finger presses, the word inside it, and the
// knob that says which way the switch is thrown.
static lv_obj_t *s_ez_act, *s_ez_word, *s_ez_knob;
// How many bytes of s_out the hold produced. Declared up here with the rest of
// the signed-transaction state rather than beside the timer that sets it,
// because widgets_drop clears it and widgets_drop is four hundred lines above
// where it used to live. It is the one flag that says a signature EXISTS, and
// the recovery screen below is reachable only while it does.
static size_t s_signed_len;
static char s_sig_fp[9];               // fingerprint of the just-signed PSBT (8 hex)
static char s_done_name[SD_NAME_LEN + 8]; // saved outname, so the ? panel can rebuild

// `rebuild` is the way BACK from the signature panel: the same bytes, the same
// screen, built again. What the OWNER set on it comes back with it.
static void qr_out_screen(size_t sw, bool rebuild);
static void mo_stop(void);            // the arrival motion, torn down with SIGN
static size_t s_qr_sw;            // signed length, kept so help can rebuild the QR screen
static bool s_help_from_qr;       // which signed screen the SIGNATURE panel returns to

bool kiss_sign_active(void) { return s_scr != NULL; }

// The figure the verify screen prints largest, so DETAILS can show the other
// unit of the SAME number. One function and two call sites, because the two
// used to be one expression each and the day the hero changed only one of them
// changed with it: the screen said 60 000 and the page one tap behind it
// offered 0.00061000 BTC as "the same total", which is a coordinator check
// that fails for a reason the reader cannot see.
//
// One recipient and it is what that recipient gets. None or several and it is
// the sum of what leaves, because there is then no single send amount to be
// the headline. See the hero in verify_screen for why that is the split.
//
// In a shared send the other wallet's change is one of those recipients and
// its coins pay most of the outputs, so send + fee was the whole transaction,
// several times what this signer puts in. What leaves THESE keys is our own
// inputs less our own change, both proven from this seed.
static uint64_t hero_sats(void)
{
    int recip = 0;
    for (int i = 0; i < (int)s_sum.n_out && i < WPSBT_MAX_OUTS; i++)
        if (!s_sum.outs[i].is_change) recip++;
    if (recip == 1)
        return s_sum.send_sats;
    if (s_sum.n_foreign_in > 0)
        return s_sum.own_in_sats > s_sum.change_sats
                   ? s_sum.own_in_sats - s_sum.change_sats : 0;
    return s_sum.send_sats + s_sum.fee_sats;
}

// Is this name one of our own signed outputs?
static bool is_signed_name(const char *nm)
{
    size_t n = strlen(nm);
    return n >= 12 && strcasecmp(nm + n - 12, "-signed.psbt") == 0;
}

// The QR-out screen's widgets and the timer that paints them.
//
// THIS BELONGS TO THE SCREEN SWITCH, NOT TO THE ABANDON, and for a long time
// it did not. Every other group of cached children in this file is nulled by
// every teardown that leaves its screen; this one was nulled by widgets_drop
// alone -- and widgets_drop is what ABANDONING calls. So any exit off the QR
// screen that was not an abandon left s_qr_tmr running against an s_qr_img
// the same exit had just deleted. qr_tick's `if (s_qr_img)` guard passes on a
// stale pointer, so wt_qr_update writes into a freed object every 250ms.
//
// Reachable today, not in theory: tapping [ ? ] beside the SIGNATURE code
// goes through sig_fp_help_cb, which deletes the screen and stops nothing,
// and the walk does that on every run. Nothing saw it. sim/lv_conf.h hands
// LVGL a 128 KB static pool, so the sanitized walk has no redzone to place on
// any widget and reports a clean run over the write.
//
// mk_screen and mk_chrome call this, which is why the fix is one line in two
// places rather than one line in six: every screen this module builds goes
// through one of them, so the QR group cannot outlive its screen by
// construction and a new exit cannot forget to drop it. The ENCODER is not
// dropped here -- qr_out_screen rebuilds through qr_enc_start, which frees the
// old one only once the new one exists.
static void qr_widgets_drop(void)
{
    if (s_qr_tmr) { lv_timer_delete(s_qr_tmr); s_qr_tmr = NULL; }
    s_qr_img = NULL; s_part_lbl = NULL;
    s_ez_act = s_ez_word = s_ez_knob = NULL;
}

// Every pointer into the screen about to go, and the timers that would call
// back into it. One function and not two copies, because the two copies had
// drifted: both nulled the QR group and neither nulled the graph group, which
// three other drop sites in this file do null.
//
// Every read of the graph group is guarded by `if (x)`, so a stale non-NULL is
// the one state that turns a guard into a dereference. Nothing reaches them
// after a drop today -- their readers are callbacks on the screen being
// deleted. That was true of Settings' pane too, right up to the day a function
// reachable from another screen read it. kiss_ui's login_teardown says the
// same thing from the other side, in a comment about the teardown that
// dereferenced a freed entry label because an earlier one nulled only the root.
// Card signing (kiss_cardtask.h): the card takes seconds, so it signs on the
// worker and this polls. Declared here because widgets_drop ends the poll.
static lv_timer_t *s_csign_tmr;
static bool s_card_signing;
// The two one shot timers of a signing: the hold's 30 ms before signing and
// the reveal's wait before delivery. Pulling the card right after signing
// closes SIGN inside that wait, and the delivery must not run on what the
// close tore down.
static lv_timer_t *s_dosign_tmr, *s_finish_tmr;

static void widgets_drop(void)
{
    if (s_csign_tmr) { lv_timer_delete(s_csign_tmr); s_csign_tmr = NULL; }
    if (s_dosign_tmr) { lv_timer_delete(s_dosign_tmr); s_dosign_tmr = NULL; }
    if (s_finish_tmr) { lv_timer_delete(s_finish_tmr); s_finish_tmr = NULL; }
    s_card_signing = false;
    s_sign_lbl = NULL;
    s_graph = NULL; s_graph_cap = NULL; s_locked = NULL;
    s_inert[0] = NULL; s_page_lbl = NULL;
    qr_widgets_drop();
    if (s_qenc) { qrt_encoder_free(s_qenc); s_qenc = NULL; }
    // The unsigned and the signed transaction, 13 KB of BSS, live here until
    // the next PSBT happens to overwrite them. kiss_scan wipes the identical
    // bytes on every exit path it has; this file had no wipe of any kind.
    //
    // Both callers are already done with them: close_cb leaves SIGN, and
    // step_back drops the loaded transaction so the next pick loads its own.
    // The QR-out screen and its easy-scan re-encode read s_out, and neither
    // comes through here -- qr_out_screen clears the widget pointers itself.
    mo_stop();                    // the arrival overlay and its timer, if any
    kiss_wipe(s_in, sizeof s_in);
    kiss_wipe(s_out, sizeof s_out);
    s_out_len = 0;
    // With the bytes gone, the length that described them is a lie, and it is
    // the flag the recovery screen tests before it offers to send a signature
    // out again. Left set, an abandoned transaction would arm a RETRY over a
    // wiped buffer on the next one.
    s_signed_len = 0;
    kiss_wipe(s_sig_fp, sizeof s_sig_fp);
    kiss_wipe(s_done_name, sizeof s_done_name);
}

static void close_cb(lv_event_t *e)
{
    (void)e;
    // Never tear the transaction down under a card that is signing it: the
    // worker is reading it. main.c holds the autolock off while the worker is
    // busy, so this is the backstop, not the plan.
    if (s_card_signing && kiss_cardtask_state() == CT_SIGNING)
        return;
    widgets_drop();
    kiss_psbt_free();
    platform_sd_unmount();
    if (s_scr) { lv_obj_delete_async(s_scr); s_scr = NULL; }
}

void kiss_sign_close(void) { close_cb(NULL); }   // idle auto-lock path

// ---- BACK means one step back, not "abandon SIGN" ----
//
// Every BACK in this flow used to be close_cb, which tears the whole thing
// down: it unmounts the card and drops the user on the home screen. Opening
// the wrong PSBT therefore cost them the entire trip back through
// SIGN > FROM SD CARD > pick the card > find the list. step_back() drops only
// the current screen and whatever transaction it had loaded; the caller then
// rebuilds the screen behind it.
// The SIGN page's own context: two tabs and the [ ? ], the RECEIVE shape.
// Declared this early because the one-step-back callbacks put the owner on
// the tab they came from.
static wt_pane_t s_cctx;
static bool s_choose_help;         // the lane is showing [ ? ], not a tab

static void step_back(void)
{
    widgets_drop();
    kiss_psbt_free();               // the next pick loads its own
    if (s_scr) { lv_obj_delete_async(s_scr); s_scr = NULL; }
}

static bool s_keep_page;   // one step back returns to the page you left

static void files_back_cb(lv_event_t *e)      // -> the SIGN page, SD CARD tab
{
    (void)e;
    lv_obj_t *parent = s_parent;
    step_back();
    s_cctx.tab = 1;                           // the card stays mounted
    s_keep_page = true;                       // ...and so does the list page
    kiss_sign_open(parent);
}

static void choose_back_cb(lv_event_t *e)     // -> the SIGN page, SCAN QR tab
{
    (void)e;
    lv_obj_t *parent = s_parent;
    step_back();
    platform_sd_unmount();                    // leaving the SD path for good
    s_cctx.tab = 0;
    kiss_sign_open(parent);
}

// ---- shared bits: thin wrappers over the kiss_theme kit (module keeps
// its s_scr; call sites keep their historical signatures) ----
// This module owns exactly ONE screen at a time. Overwriting s_scr without
// deleting what it pointed at does not close that screen, it orphans it: the
// old one stays parented to s_parent, underneath the new one, and the only way
// to find out is to press BACK enough times to peel the top one off and see a
// transaction you already left.
//
// Every call site clears s_scr itself rather than leaning on the recovery
// below, because clearing it is never just the delete: the hold timer ticks
// against s_sweep and the graph, and those and s_sign_lbl all point into the
// outgoing screen. mk_screen() cannot see any of that, so a call site that let
// it do the tidying would leave a timer widening a freed sweep. The branch
// below is a net, not a mechanism.
#ifdef SIMULATOR
int g_sign_orphaned_screens;          // sim_main.c fails the walk on this
#endif

static void mk_screen(lv_obj_t *parent, const char *title, const char *sub)
{
    if (s_scr) {
        // Every real call site deletes and nulls s_scr before it gets here, so
        // reaching this branch is always a bug, never housekeeping. On device
        // it recovers silently; in the sim it fails the walk, which is the
        // regression test -- the frames cannot catch this on their own, because
        // an orphan is perfectly hidden under the screen that replaced it right
        // up until the moment a BACK uncovers it.
#ifdef SIMULATOR
        g_sign_orphaned_screens++;
        fprintf(stderr, "ORPHANED SIGN SCREEN: mk_screen(\"%s\") ran with a live "
                        "s_scr; the outgoing screen stays parented underneath\n",
                title ? title : "");
#endif
        lv_obj_delete_async(s_scr);
    }
    qr_widgets_drop();          // the outgoing screen's, whatever it was
    s_scr = wt_screen(parent, title, sub);
    // The chrome contract's HEADER only. The rest of the contract stops at
    // this chain's door on purpose: the hero, the facts strip and the graph
    // fill 64..390, they are device-tested, and the middle of the sign flow
    // does not move for a hairline. The title identity still lands, so SIGN
    // reads as the same device as every page around it.
    wt_chrome_head(s_scr);
}

// Same net, for the screens on the full contract: the chooser, the file
// list, the REMOVE list and the empty states.
static void mk_chrome(lv_obj_t *parent, const char *title)
{
    if (s_scr) {
#ifdef SIMULATOR
        g_sign_orphaned_screens++;
        fprintf(stderr, "ORPHANED SIGN SCREEN: mk_chrome(\"%s\") ran with a "
                        "live s_scr; the outgoing screen stays parented "
                        "underneath\n", title ? title : "");
#endif
        lv_obj_delete_async(s_scr);
    }
    qr_widgets_drop();
    s_scr = wt_chrome(parent, title);
}

// wt_note in a colour other than MUT: the STOP-red refusals and the amber
// prompts on the SD screens are notes like any other, they just are not grey.
static lv_obj_t *wt_note_col(lv_obj_t *par, const char *txt, int x, int y,
                             int w, int h, lv_color_t col)
{
    lv_obj_t *l = wt_note(par, txt, x, y, w, h);
    lv_obj_set_style_text_color(l, col, 0);
    return l;
}

static lv_obj_t *mk_lbl(const char *txt, int x, int y, const lv_font_t *f, lv_color_t col)
{
    return wt_lbl(s_scr, txt, x, y, f, col);
}

// The nth TERM out of S_GLOSSARY_B, which every locale already writes one
// `TERM: definition` per line -- the same string the explainers page reads and
// the same split, wt_split_colon, that reads it there.
//
// It exists so the graph can label its change strand with the word the glossary
// teaches, in 21 locales, without a twenty-second key. S_CHANGE_TAG was the
// obvious candidate and is the wrong length: "change back to you, verified
// here" is a panel's caption, and the graph row has ~200px beside a mono23
// amount. The claim that clause makes belongs to the panel's WT_OK border,
// which the graph replaces with the accent on the strand itself.
//
// Order is GLOSS_ICONS' order: 0 inputs, 1 outputs, 2 change, 3 txid,
// 4 fee rate, 5 locktime, 6 derivation path, 7 descriptor.
//
// The table itself is up here now, beside the words it marks, because the
// graph rows use it too: a mark on every row is what tells the fee from the
// send without asking the reader to compare two shades of white, and the mark
// it uses has to be the one the glossary teaches for that word rather than a
// second one invented for this screen. It used to sit beside the DETAILS
// glossary page, 2200 lines down, which is the only reader it had.
//
// Every glyph is already baked into the Latin faces (tools/fonts/gen_fonts.sh),
// so this costs no font work and no flash. Chosen to mean the thing without the
// word: coins arriving, coins leaving, the part that comes back, a marker for
// finding it later, scissors for what you pay for speed, a lock for the
// earliest it may confirm, a folder for a path, and an open eye for the map
// that can watch but not spend.
static const char *const GLOSS_ICONS[] = {
    LV_SYMBOL_DOWNLOAD,     // INPUTS
    LV_SYMBOL_UPLOAD,       // OUTPUTS
    // A RETURN arrow, not the loop. LV_SYMBOL_LOOP is this device's "tapping
    // this cycles it in place" mark -- every Settings row that advances through
    // a list wears it, and so does the amount on the sign hero one line above
    // this one, where a tap flips sats and BTC. So the change row said "tap to
    // cycle" in the same glyph, on the same screen, about a number that does
    // not cycle. Change is money coming BACK, which is what this arrow draws.
    LV_SYMBOL_NEW_LINE,     // CHANGE
    LV_SYMBOL_GPS,          // TXID
    LV_SYMBOL_CUT,          // FEE RATE
    WT_ICON_LOCK,           // LOCKTIME
    LV_SYMBOL_DIRECTORY,    // DERIVATION PATH
    LV_SYMBOL_EYE_OPEN,     // DESCRIPTOR
};

static const char *gloss_line(int idx, char *head, size_t head_len)
{
    const char *p = tr(STR_S_GLOSSARY_B);
    for (int i = 0; i < idx && p; i++) {
        p = strchr(p, '\n');
        if (p) p++;
    }
    if (!p || !*p) { if (head_len) head[0] = 0; return ""; }
    // One line at a time into a buffer this call owns, because wt_split_colon
    // writes the term into `head` and hands back a pointer INTO the line it was
    // given -- a pointer into the translation table would be to a string with
    // the next seven terms still attached.
    static char line[160];
    const char *nl = strchr(p, '\n');
    size_t n = nl ? (size_t)(nl - p) : strlen(p);
    if (n >= sizeof line) n = sizeof line - 1;
    memcpy(line, p, n);
    line[n] = 0;
    const char *def = wt_split_colon(line, head, head_len);
    return def ? def : "";
}

// Just the term, for a caller that only needs the word.
static const char *gloss_term(int idx)
{
    static char head[64];
    gloss_line(idx, head, sizeof head);
    return head;
}

static const char *sp_onchain_note(void)
{
    // The two prefixes are arguments, so this reads the same in every locale
    // instead of falling back to the generic badge note outside English.
    static char buf[200];
    snprintf(buf, sizeof buf, tr(STR_S_SP_ONCHAIN_FMT),
             s_sum.testnet ? "tsp1" : "sp1",
             s_sum.testnet ? "tb1p" : "bc1p");
    return buf;
}

// kiss_psbt.c stays LVGL/i18n-free (it feeds the desktop test runner and the
// fuzzer), so its English STOP reasons are mapped to translations here, at the
// UI boundary. Unknown reasons fall back to the raw English string.
static const char *tr_reason(const char *r)
{
    static const struct { const char *en; int id; } MAP[] = {
        {"nonstandard output script", STR_P_NONSTD_OUT},
        {"an input asks its coin for a minimum age", STR_P_RELLOCK},
        {"malformed: tx/psbt count mismatch", STR_P_MALFORMED},
        {"too many outputs", STR_P_TOO_MANY_OUTS},
        {"sighash is not ALL", STR_P_SIGHASH},
        {"input is not this wallet's", STR_P_NOT_MINE},
        {"wrong network: mainnet transaction", STR_P_WRONG_NET_MAIN},
        {"wrong network: testnet transaction", STR_P_WRONG_NET_TEST},
        {"unsupported input derivation path", STR_P_BAD_PATH},
        {"input's previous transaction does not match", STR_P_PREV_MISMATCH},
        {"legacy input needs its full previous transaction", STR_P_LEGACY_PREV},
        {"input amount unverifiable", STR_P_AMT_UNVERIFIED},
        // Two inputs naming one coin: no node accepts it, and nothing the
        // owner can do on the device fixes it.
        {"input spends the same coin twice", STR_P_MALFORMED_TX},
        {"input is already final", STR_P_IN_FINAL},
        {"input amount over 21M BTC (corrupt)", STR_P_AMT_HUGE_IN},
        {"input script does not re-derive", STR_P_IN_NO_DERIVE},
        // Its sibling: both verdicts come out of the same rederive_matches
        // call, one for a script that will not rebuild and one for a keypath
        // naming a pubkey that does not derive. Neither is fixable from the
        // device, so the owner does the same thing about both, and the pair
        // stays distinct where that is worth something -- the serial log,
        // which writes the raw reason. NOT STR_P_NOT_MINE: that string owns
        // the fingerprint panel below, and a pubkey mismatch can carry a
        // fingerprint that matches, which would draw two identical
        // fingerprints under a refusal saying they differ.
        {"input derivation pubkey does not match", STR_P_IN_NO_DERIVE},
        // A second derivation naming this wallet beside the real one, or one
        // deeper than any key of ours: the claim cannot be checked, which is
        // what both of these strings already tell the owner.
        {"input key derivations conflict", STR_P_IN_NO_DERIVE},
        {"too many outputs to verify safely", STR_P_TOO_MANY_VERIFY},
        {"too many input addresses to count safely", STR_P_TOO_MANY_VERIFY},
        {"output amount over 21M BTC (corrupt)", STR_P_AMT_HUGE_OUT},
        {"change address does not re-derive", STR_P_CHANGE_NO_DERIVE},
        {"output key derivations conflict", STR_P_CHANGE_NO_DERIVE},
        {"outputs exceed inputs", STR_P_OUT_GT_IN},
        {"unknown data in this transaction", STR_P_UNKNOWN_DATA},
        {"SP output needs PSBTv2", STR_P_SP_NEED_V2},
        {"silent payments need native segwit inputs", STR_P_SP_INPUTS},
        // A Satochip signs ECDSA hashes and never hands out a private key,
        // and both sides of a silent payment need one (kiss_psbt.c).
        {"silent payments cannot be signed by a Satochip", STR_P_SP_CARD},
        // BIP376 receive-spend failures. "not this wallet's" reuses the exact
        // send-side wording; the malformed-field cases map to the generic
        // malformed-tx string (rare, hostile-input paths) to avoid new i18n keys.
        {"silent-payment input is not this wallet's", STR_P_NOT_MINE},
        {"silent-payment input must be taproot", STR_P_MALFORMED_TX},
        {"malformed SP spend derivation", STR_P_MALFORMED_TX},
        {"malformed SP tweak", STR_P_MALFORMED_TX},
        {"silent payment key derivation failed", STR_P_SP_DERIVE},
        {"silent payment derivation failed", STR_P_SP_DERIVE},
        {"silent payment self-check failed", STR_P_SP_DERIVE},
        {"too many inputs for silent payments", STR_P_SP_DERIVE},
        {"malformed SP output info", STR_P_SP_INFO},
        // A silent payment paid together with another signer. Every share of
        // theirs is checked against its proof and the key its input spends;
        // the two ways that check fails say the same thing to the owner. An
        // input whose key cannot be told has no share looked at, and it may
        // be the owner's own, so that sentence names nobody.
        {"other signer's share does not verify", STR_P_SP_SHARE_BAD},
        {"other signer's share has no proof", STR_P_SP_SHARE_BAD},
        {"other signer's input key does not match", STR_P_IN_NO_PATH},
        {"shared send needs P2WPKH or P2TR inputs", STR_P_SP_SHARED_INPUTS},
        // The coordinator's half that this signer could not stand behind: a
        // share for the whole transaction beside an input that is not ours,
        // or an output script the shares do not derive.
        {"shared send carries a global share", STR_P_SP_DERIVE},
        {"output script set before all shares", STR_P_SP_DERIVE},
        {"silent payment script does not match", STR_P_SP_DERIVE},
        {"malformed SP output label", STR_P_SP_INFO},
        {"SP label without output info", STR_P_SP_INFO},
        {"malformed transaction (v2 fields)", STR_P_MALFORMED_TX},
        {"malformed transaction (v2 extract)", STR_P_MALFORMED_TX},
        {"malformed transaction", STR_P_MALFORMED_TX},
    };
    for (size_t i = 0; i < sizeof MAP / sizeof MAP[0]; i++)
        if (strcmp(r, MAP[i].en) == 0) return tr(MAP[i].id);
    // A reason with no entry here reaches the refusal screen as the C string
    // itself: developer English, in every one of the 21 locales, on the one
    // screen whose whole job is telling an owner why their money is not
    // moving. Three were in that state at once and none of them looked like
    // a bug in the source, so tools/check_stop_reasons.py asks the question
    // mechanically now. Kept as a fallback rather than an abort: showing the
    // raw reason still beats showing nothing.
    return r;
}

// What the owner can DO about a refusal, when there is anything. Almost never:
// a malformed PSBT, a sighash this signer does not sign, a script it cannot
// read -- none of those is fixable from the device, and inventing an
// instruction for them would be worse than the silence. So this is a lookup
// rather than a second field on all thirty reasons; the asymmetry is real and
// worth showing.
//
// Four refusals are different, and they group into two things an owner can
// actually go and do.
//
// A coordinator that stripped the previous transactions can be told to put
// them back, and it costs it nothing. Three reasons are that same fault caught
// at three depths -- the amounts cannot be proven, a legacy input has no
// previous transaction at all, one input's amount will not verify -- and the
// remedy is one sentence for all three. It was written for the first of them
// and the other two dead-ended beside it.
//
// A transaction for the other network is the other: it is not the coordinator
// misbehaving, it is the two sides set to different chains, and the row that
// fixes it is two taps away.
//
// The ownership refusal is NOT here. It has both fingerprints to show and it
// draws them, so verify_screen answers that one itself.
static const char *stop_body(const char *r)
{
    if (strcmp(r, "legacy input needs its full previous transaction") == 0 ||
        strcmp(r, "input amount unverifiable") == 0)
        return tr(STR_S_WHY_UNPROVEN);
    if (strcmp(r, "wrong network: mainnet transaction") == 0 ||
        strcmp(r, "wrong network: testnet transaction") == 0)
        return tr(STR_S_STOP_NET_B);
    return NULL;
}

// same grouped-by-4 convention as the Receive screen: visual compare against
// the coordinator is the whole point of this screen
#define group4   wt_group4
#define fmt_sats wt_fmt_sats

// One BIP68 age in words. Blocks stay blocks; time is rounded UP to minutes,
// hours or days, so the screen never says a coin is old enough sooner than
// the transaction needs it to be.
static void rel_age_str(int kind, uint32_t age, char *out, size_t n)
{
    if (kind == WPSBT_REL_BLOCKS)
        snprintf(out, n, tr(STR_S_RLOCK_BLOCKS_FMT), (unsigned)age);
    else if (age <= 3600)
        snprintf(out, n, tr(STR_S_RLOCK_MIN_FMT), (unsigned)((age + 59) / 60));
    else if (age <= 2 * 86400)
        snprintf(out, n, tr(STR_S_RLOCK_HOURS_FMT), (unsigned)((age + 3599) / 3600));
    else
        snprintf(out, n, tr(STR_S_RLOCK_DAYS_FMT), (unsigned)((age + 86399) / 86400));
}

// The largest age any input asks for, over every input. Inputs may ask in
// blocks and in time at once, and the two cannot be compared, so both are
// named then.
static void rel_max_str(char *out, size_t n)
{
    char b[32] = "", s[32] = "";
    if (s_sum.rel_blocks_max)
        rel_age_str(WPSBT_REL_BLOCKS, s_sum.rel_blocks_max, b, sizeof b);
    if (s_sum.rel_secs_max)
        rel_age_str(WPSBT_REL_TIME, s_sum.rel_secs_max, s, sizeof s);
    snprintf(out, n, "%s%s%s", b, *b && *s ? " / " : "", s);
}

// The absolute lock as a reader can place it: the block number, or for a lock
// set as a time, the UTC date and, where there is room, the clock.
static void lock_when_str(char *out, size_t n, bool clock)
{
    if (!wpsbt_lock_is_time(s_sum.locktime)) {
        snprintf(out, n, "%u", (unsigned)s_sum.locktime);
        return;
    }
    unsigned y, mo, d, h, mi;
    wpsbt_utc(s_sum.locktime, &y, &mo, &d, &h, &mi);
    // Already in range (the year ends at 2106); the modulos only let GCC's
    // format-truncation check see that the text fits.
    y %= 10000u; mo %= 100u; d %= 100u; h %= 100u; mi %= 100u;
    if (clock)
        snprintf(out, n, "%04u-%02u-%02u %02u:%02u", y, mo, d, h, mi);
    else
        snprintf(out, n, "%04u-%02u-%02u", y, mo, d);
}

// ---- signing ----
// This screen's lane is 24..776, not the page's 48..752, because its panels are
// drawn at sg_panel(24, y, 752). So its corner is 776 and its exits are pinned
// against that, not against WT_BACK_X.
#define SG_BACK_X    SX(672)   // 672..776, the 104px exit on the verify row
#define SG_BACK_X140 SX(636)   // 636..776, the standard 140px exit
#define SG_DETAILS_X SX(366)   // 366..516
#define SG_HOLD_X     SX(48)   // 48..358, off the corner: it signs the transaction
#define SG_HOLD_W    SX(310)   // the track; the kit measures the knob's travel in it


// The ? explainer: what the SIGNATURE code is for. Same pattern as the entropy
// screen's WHY THREE SOURCES. BACK rebuilds the SD signed screen from the saved
// outname (the file is written; nothing is re-signed).
static void done_screen(const char *outname);
static void sig_help_back_cb(lv_event_t *e)
{
    (void)e;
    if (s_help_from_qr) qr_out_screen(s_qr_sw, true);
    else                done_screen(s_done_name);
}

// A code chip for the comparison rows below: wt_chip with its label in mono.
// Mono because the whole point of the code is digit for digit comparison, and
// INK because the code is the subject, not the furniture around it.
static lv_obj_t *sig_code_chip(lv_obj_t *row, const char *code)
{
    lv_obj_t *c = wt_chip(row, code, false);
    lv_obj_t *l = lv_obj_get_child(c, 0);
    lv_obj_set_style_text_font(l, wt_font_mono21(), 0);
    lv_obj_set_style_text_color(l, INK_COL, 0);
    return c;
}

// "XXXX XXXX": the eight hex of the signature, uppercased and split in two,
// which is how it gets read out loud and how it lines up against a second
// signer's. One formatter, because the panel and both exit screens print it.
static void sig_fp_code(char *out, size_t len)
{
    snprintf(out, len, "%c%c%c%c %c%c%c%c",
             toupper((unsigned char)s_sig_fp[0]), toupper((unsigned char)s_sig_fp[1]),
             toupper((unsigned char)s_sig_fp[2]), toupper((unsigned char)s_sig_fp[3]),
             toupper((unsigned char)s_sig_fp[4]), toupper((unsigned char)s_sig_fp[5]),
             toupper((unsigned char)s_sig_fp[6]), toupper((unsigned char)s_sig_fp[7]));
}

static void sig_fp_help_cb(lv_event_t *e)
{
    (void)e;
    lv_obj_t *parent = lv_obj_get_parent(s_scr);
    // EVERY cached child is dropped BEFORE the delete, never after.
    //
    // lv_obj_delete is synchronous and sends LV_EVENT_DELETE as it goes. The
    // slide bar's hold_press_cb answers that event, and it reaches back here
    // through hold_reset -> sign_slide_move, whose first line is
    // `if (s_graph) wt_bundle_hold(s_graph, ...)`. With the assignments after
    // the delete, s_graph is still a non NULL pointer to a child the same
    // delete has already freed, so the guard passes and the read is a use
    // after free -- ASAN, on the Turkish walk:
    //
    //   heap-use-after-free  lv_obj_get_event_count <- wt_bundle_hold
    //     <- sign_slide_move <- hold_reset <- hold_press_cb
    //     <- obj_delete_core <- lv_obj_delete <- glossary_cb
    //   freed by: obj_delete_core, the same lv_obj_delete
    //
    // Nulled first, the guard does what it was written to do. Locale
    // dependent only by accident: it needs the slide to be mid gesture when
    // the page goes, and how long the text is decides that.
    lv_obj_t *dying = s_scr;
    s_scr = NULL; s_sign_lbl = NULL;
    s_graph = NULL; s_graph_cap = NULL; s_locked = NULL;
    s_inert[0] = NULL; s_page_lbl = NULL;
    lv_obj_delete(dying);
    mk_screen(parent, tr(STR_S_SIG_FP_HELP_T), NULL);

    // This device's own code first, real and big. It is on the screen behind
    // this one too now, at mono21 or mono23; here it is the subject rather
    // than a value in a row, and the two example rows below compare against
    // it -- a panel that taught the comparison without showing the reader
    // which code was theirs made them go back to find out.
    if (s_sig_fp[0]) {
        char code[12];
        sig_fp_code(code, sizeof code);
        lv_obj_t *own = mk_lbl(code, 0, SY(74), wt_font_mono23(), INK_COL);
        lv_obj_update_layout(own);
        lv_obj_set_x(own, (SCREEN_W - lv_obj_get_width(own)) / 2);
    }

    // Matching display codes are only a comparison aid: compromised firmware
    // can show an honest code while exporting different signature bytes.
    // The codes are invented, and deliberately not this device's own format
    // example from the signed screen: these chips are two DIFFERENT devices.
    lv_obj_t *r1 = wt_diagram_row(s_scr);
    sig_code_chip(r1, "3F00 C01D");
    wt_diagram_op(r1, "=");
    sig_code_chip(r1, "3F00 C01D");
    // No green tick: a match on the suspect device is not a safety verdict.
    lv_obj_align(r1, LV_ALIGN_TOP_MID, 0, SY(116));

    lv_obj_t *r2 = wt_diagram_row(s_scr);
    sig_code_chip(r2, "3F00 C01D");
    wt_diagram_op(r2, LV_SYMBOL_CLOSE);
    sig_code_chip(r2, "8A41 77E2");
    lv_obj_t *warn = wt_diagram_op(r2, LV_SYMBOL_WARNING);
    lv_obj_remove_flag(warn, WT_FLAG_ACCENT);          // a verdict, as above
    lv_obj_set_style_text_color(warn, wt_ink_for(WARN_COL), 0);
    lv_obj_set_style_text_font(warn, wt_font23(), 0);
    lv_obj_align(r2, LV_ALIGN_TOP_MID, 0, SY(162));

    // Ruled claims under the picture: wt_why_body splits the answer the copy
    // was already written in without asking for a new string in twenty one
    // locales. Started below the rows, so the body takes whatever rung fits
    // the room the diagram left it.
    wt_body_para(s_scr, tr(STR_S_SIG_FP_HELP_B), SY(216));
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(592), WT_ACTION_Y, SX(160),
                    true, sig_help_back_cb, NULL);
}


// Which screen the panel has to rebuild on the way back. The exit screens are
// built by two different functions and neither is reachable from the other, so
// the chip carries its own answer rather than the panel guessing from state.
static void sig_fp_open_cb(lv_event_t *e)
{
    s_help_from_qr = lv_event_get_user_data(e) != NULL;
    sig_fp_help_cb(NULL);
}

// Where the exit screen drew the signature code, in SCREEN coordinates, so
// the motion knows where to fly it. Filled by the two builders because the
// pair itself is drawn into a card and knows only card-relative numbers.
static int s_sig_val_x, s_sig_val_y;
static const lv_font_t *s_sig_val_f;

// round_chip's diameter. The pair has to be measured before it is drawn so a
// right aligned caller knows where to start.
#define SIG_CHIP_D WT_HELP_CHIP_D

// The signature code and the "?" that opens its panel, as one pair.
//
// DECIDED: the code is a VALUE on the exit screens again, and it is accent.
// beta7 moved it into the panel and left "SIGNATURE" as a caption with nothing
// under it -- on the screens whose whole job is to hand back the one thing a
// second signer can be checked against. The panel was the right home for the
// TEACHING and was never the right home for the fact. The ring and the glyph
// take the accent with the code: they are one thing, and a grey chip beside an
// accent value read as two.
static int sig_pair_w(const lv_font_t *f)
{
    if (!s_sig_fp[0]) return SIG_CHIP_D;       // caption and the "?", nothing to show
    char code[12];
    sig_fp_code(code, sizeof code);
    lv_point_t sz;
    lv_text_get_size(&sz, code, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return sz.x + 14 + SIG_CHIP_D;
}

static void sig_value_pair(lv_obj_t *par, int x, int y, bool from_qr,
                           const lv_font_t *f)
{
    int cx = x;
    if (s_sig_fp[0]) {
        char code[12];
        sig_fp_code(code, sizeof code);
        lv_obj_t *v = wt_lbl(par, code, x, y, f, wt_accent());
        lv_obj_add_flag(v, WT_FLAG_ACCENT);
        lv_obj_update_layout(v);
        cx = x + lv_obj_get_width(v) + 14;
    }
    // Centred on the value's line rather than sharing its top: the ring is
    // 30px and a mono21 line is 26, so one y for both sat the chip a rung low.
    // The ring's corner is placed, so the kit's grow is added back and the
    // pair measures what it draws (see WT_HELP_CHIP_GROW).
    wt_help_chip(par, cx + WT_HELP_CHIP_GROW,
                 y + WT_HELP_CHIP_GROW + (lv_font_get_line_height(f) - SIG_CHIP_D) / 2,
                 wt_accent(), sig_fp_open_cb, from_qr ? (void *)1 : NULL);
}

// The full-address card's opener, declared up here because the receipt draws a
// destination long before the card that opens one is defined. See addr_tap_cb.
static void addr_tap_cb(lv_event_t *e);

// The receipt: what left, what it cost, and where it went, in one card.
//
// Three rows, each a mark and a fact, and every one of them a string that was
// already on the verify screen wearing the same glyph -- RECIPIENT GETS with
// the download arrow, NETWORK FEE with the scissors, the destination with the
// GPS pin the DETAILS output rows use. Nothing new is taught here; the point is
// that the page you signed and the page that says you signed it agree.
//
// Muted, not accent. The tick below is the accent on this screen and it is the
// claim being made; a card of facts competing with it in the same colour would
// make the answer harder to find, which is ADDENDUM-02 rule 3.
static void done_summary(int y)
{
    // 168, and the two amounts take the top of it side by side: they are one
    // fact split in half, the way the hero on the verify screen showed it. A
    // WT_DIV rule under them says where the money went is a different fact.
    const int H = SY(168);
    lv_obj_t *c = wt_card(s_scr, SX(48), y, SX(704), H);

    // Recipient and fee side by side, because they are the two halves of the
    // number the hero on the verify screen showed as one.
    // Scaled, on every board: the two halves split the card the way they do on
    // the 4.3in, where both fold to the numbers they always were. They were
    // literals there and scaled only on the 3.5in, whose 422 wide card cut an
    // unscaled 400 to a mark and a digit; the 7in and the 5in then drew the fee
    // 400 px in on cards 901 and 1126 wide, and on the 5in at its own type the
    // two amounts ran together into one line.
    struct { const char *icon; int str; uint64_t sats; int x; } cells[2] = {
        { LV_SYMBOL_DOWNLOAD, STR_S_SENDING_CAP, s_sum.send_sats, SX(20) },
        { LV_SYMBOL_CUT,      (s_sum.caution_flags & WPSBT_C_UNVERIFIED_AMT)
                              ? STR_S_FEE_UNVERIFIED : STR_S_FEE,
                                                 s_sum.fee_sats,  SX(400) },
    };
    // Both figures step down the ladder together until each fits its half,
    // on every board. It was one rung and on the 3.5in only, so elsewhere a
    // 10 BTC fee ran off the card and lost its unit, and a large send ran
    // into the fee beside it. Past the last rung a figure puts its unit on a
    // second line rather than lose a digit.
    const lv_font_t *const vlad[] = { wt_font34(), wt_font28(), wt_font23(),
                                      wt_font14() };
    const lv_font_t *vf = vlad[0];
    bool v_unit_down[2] = { false, false };
    for (int r = 0; r < 4; r++) {
        bool over = false;
        for (int i = 0; i < 2; i++) {
            char a[40], b[64];
            wt_fmt_amount(cells[i].sats, a, sizeof a);
            snprintf(b, sizeof b, "%s %s", a, wt_denom_unit());
            lv_point_t vs;
            lv_text_get_size(&vs, b, vlad[r], 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            const int lane = (i ? SX(704) : cells[1].x) - cells[i].x - SX(20);
            v_unit_down[i] = vs.x > lane;
            if (vs.x > lane) over = true;
        }
        vf = vlad[r];
        if (!over) break;
    }
#if KISS_NARROW
    // The CAPTIONS get the same treatment, because on this card they are the
    // wider half: IL DESTINATARIO RICEVE ran under the scissors and COMMISSIONE
    // DI RETE off the card's edge. Each lane ends at the next column's mark or
    // at the card's inner edge. Both captions give up their tracking together
    // when either needs it; one that still does not fit wraps, and the pair
    // starts higher and the amounts drop a rung so the rule under them stays.
    int cap_ls = 2, cap_y = SY(18), val_y = SY(44);
    int cap_lane[2];
    bool cap_wrap[2] = { false, false };
    {
        int lines = 1;
        for (int i = 0; i < 2; i++)
            cap_lane[i] = (i ? SX(704) - SX(20) : cells[1].x - SX(12))
                          - (cells[i].x + SX(30));
        for (int pass = 0; pass < 2; pass++) {
            bool over = false;
            for (int i = 0; i < 2; i++) {
                const char *cp = tr(cells[i].str);
                lv_point_t cs;
                lv_text_get_size(&cs, cp, wt_chrome18(cp), cap_ls, 0,
                                 LV_COORD_MAX, LV_TEXT_FLAG_NONE);
                if (cs.x > cap_lane[i]) over = true;
            }
            if (!over) break;
            if (pass == 0) cap_ls = 0;
        }
        for (int i = 0; i < 2; i++) {
            const char *cp = tr(cells[i].str);
            const lv_font_t *cf = wt_chrome18(cp);
            lv_point_t cs;
            lv_text_get_size(&cs, cp, cf, cap_ls, 0, cap_lane[i],
                             LV_TEXT_FLAG_NONE);
            const int n = cs.y / lv_font_get_line_height(cf);
            if (n > 1) {
                cap_wrap[i] = true;
                if (n > lines) lines = n;
                const int bottom = SY(6) + cs.y;
                if (bottom > val_y) val_y = bottom;
            }
        }
        if (lines > 1) {
            cap_y = SY(6);
            // The amounts' line box has to end above the rule at SY(104).
            if (val_y + lv_font_get_line_height(vf) > SY(104) - 2 &&
                vf == wt_font34())
                vf = wt_font28();
        }
    }
#endif
    for (int i = 0; i < 2; i++) {
        char a[40], b[64];
        // The marks take the accent now. The 48px tick that used to be the
        // only accent on this screen is gone (see signed_title_row), so the
        // colour is free -- and these are the same three marks, in the same
        // order, the verify screen lit before the signature existed.
        //
        // A rung UP, both of them. The LADDER gate's whole subject is a mark
        // set rungs below the words it belongs to, and these two sat at font14
        // beside a caption that has moved to 17 and an amount that has moved
        // to 34. Nothing on either exit screen reads below the 17px rung now.
        lv_obj_t *ic = wt_lbl(c, cells[i].icon, cells[i].x,
#if KISS_NARROW
                              cap_y + SY(20) - SY(18),
#else
                              SY(20),
#endif
                              wt_font23(),
                              wt_accent());
        lv_obj_add_flag(ic, WT_FLAG_ACCENT);
        const char *cp = tr(cells[i].str);
#if KISS_NARROW
        lv_obj_t *cl = wt_lbl(c, cp, cells[i].x + SX(30), cap_y, wt_chrome18(cp),
                              MUT_COL);
        lv_obj_set_style_text_letter_space(cl, cap_ls, 0);
        if (cap_wrap[i]) {
            lv_obj_set_width(cl, cap_lane[i]);
            lv_label_set_long_mode(cl, LV_LABEL_LONG_WRAP);
        }
        const int vy = val_y;
#else
        lv_obj_t *cl = wt_lbl(c, cp, cells[i].x + SX(30), SY(18), wt_chrome18(cp),
                              MUT_COL);
        lv_obj_set_style_text_letter_space(cl, 2, 0);
        const int vy = SY(44);
#endif
        wt_fmt_amount(cells[i].sats, a, sizeof a);
        snprintf(b, sizeof b, v_unit_down[i] ? "%s\n%s" : "%s %s", a,
                 wt_denom_unit());
        lv_obj_t *v = wt_lbl(c, b, cells[i].x, vy, vf, INK_COL);
        wt_denom_bind(v);
    }

    // The destination, folded exactly as the screen before this one folded it.
    // Change outputs are skipped for the same reason they are skipped there:
    // an address the device proved is its own is not where the money went.
    //
    // One recipient, or none -- never the first of several. RECIPIENT GETS
    // above carries the total across every destination, and this line used to
    // print the first address it found under it and stop. Two recipients and
    // the receipt stated, in the shape of a fact, that the whole amount went to
    // an address that got part of it; the owner keeps this page, or photographs
    // it, and nothing later contradicts it.
    //
    // The verify screen decided this already and the reason is written there:
    // above one recipient every strand carries its own address, because "a
    // single line below it could name the first and no other". There is no
    // graph on a 104px card, so the count takes the slot instead -- in the
    // string the DETAILS page already uses for exactly this fact, so the honest
    // version costs nothing in 21 locales.
    uint32_t n_recip = 0, n_ours = 0;
    int only = -1;
    for (int i = 0; i < (int)s_sum.n_out && i < WPSBT_MAX_OUTS; i++) {
        if (s_sum.outs[i].is_change) { n_ours++; continue; }
        if (!n_recip++) only = i;
    }
    wt_line_rule(c, SX(20), SY(104), SX(704) - SX(40));
    if (n_recip == 1) {
        // mono23. This is WHERE the money went, on the screen that confirms it
        // went -- an owner reads it against their coordinator, so it is not a
        // mark and font14 is not its size. The GPS glyph beside it IS a mark
        // and keeps font14.
        lv_obj_t *pin = wt_lbl(c, LV_SYMBOL_GPS, SX(20), SY(122), wt_font23(),
                               wt_accent());
        lv_obj_add_flag(pin, WT_FLAG_ACCENT);
        // wt_addr_short already lights the last eight characters in the
        // accent, which is what this row is FOR -- the tail is what an owner
        // reads against their coordinator. Nothing to wrap here.
        lv_obj_t *ad = wt_addr_short(c, s_sum.outs[only].addr, wt_font_mono23());
        lv_obj_set_pos(ad, SX(50), SY(120));
        // A FOLDED ADDRESS IS A CONTROL EVERYWHERE ELSE IT IS DRAWN. Every
        // strand on the verify graph opens its own full address (see
        // wt_bundle_addr_tap) and so does every row on the DETAILS outputs
        // page; this one line was the exception, and it is the line an owner
        // reads back to their coordinator after the signature exists. The fold
        // hides the middle by design, so a screen that folds without opening is
        // a screen that shows part of an address and offers no way to see the
        // rest.
        //
        // Same handler and therefore the same card: the address blocked in
        // fours with the compared tail lit, over the two-entry lesson. The
        // press nudge is the graph's own, so the two feel like one control.
        lv_obj_add_flag(ad, LV_OBJ_FLAG_CLICKABLE);
        // 16, up from 8, and the number is the ROW rather than a guess. The
        // line is mono23, so the object is 24px tall and 8px of slop made a
        // 40px target -- about 3mm on this panel. It opened every time under a
        // simulated tap, which lands dead centre, and would not open under a
        // finger on the bench; the owner reported it as the card not opening
        // at all. A control that only a machine can hit is not a control.
        //
        // 16 takes it to the band the address already owns: the WT_DIV rule
        // sits 16px above at card-y 92 and the card ends 16px below at 148, so
        // the target is now 92..148 and stops exactly where the row does. It
        // can grow no further without reaching into the amounts above or off
        // the card, and it needs to grow no further -- 56px is a finger.
        // Nothing moves on the glass; only what counts as a press.
        lv_obj_set_ext_click_area(ad, 16);
        lv_obj_set_style_translate_x(ad, 0, 0);
        lv_obj_set_style_translate_x(ad, SX(4), LV_STATE_PRESSED);
        lv_obj_add_event_cb(ad, addr_tap_cb, LV_EVENT_CLICKED,
                            (void *)s_sum.outs[only].addr);
    } else if (n_recip > 1) {
        char b[80];
        snprintf(b, sizeof b, tr(STR_S_D_OUTPUTS_FMT),
                 (unsigned)s_sum.n_out, (unsigned)n_ours);
        lv_obj_t *lm = wt_lbl(c, LV_SYMBOL_LIST, SX(20), SY(122), wt_font23(),
                              wt_accent());
        lv_obj_add_flag(lm, WT_FLAG_ACCENT);
        // font23, matching the address this row stands in for. The single
        // recipient branch above draws WHERE the money went at mono23 and this
        // is the same fact counted, so at font14 the card said one of its two
        // destinations facts in a mark's size. Sans, not mono: it is a
        // translated string and the mono set has no CJK.
        lv_obj_t *l = wt_lbl(c, b, SX(50), SY(120), wt_font23(), MUT_COL);
        lv_obj_set_width(l, SX(614));
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    }
}

// The tick, the word, and the cursor. Nothing else on the row.
//
// DECIDED: the montserrat48 tick at y=236 and the padlock beside it are GONE,
// and the tick joins the title. SIGNED was claimed three times on this screen
// -- the page title, that 48px checkmark, and a note under it -- while the two
// facts an owner actually leaves with, which file and what to do next, had no
// room. One claim, once, on the row that already carries the word.
//
// ...and then OUTPUTS FIXED went too, which is what took the last parameter
// off this function. It was a font14 pair riding the title of the one screen
// whose whole job is to say what to do next, and it answered a question about
// sighash flags the owner was asked and had already approved two screens back.
// Both exit screens carry the same head now.
static void signed_title_row(void)
{
    // Measured before anything is placed. The title has to be re-fitted to the
    // lane the tick leaves, and fitting it after the move would put the cursor
    // wherever the old width happened to end.
    lv_point_t ts;
    lv_text_get_size(&ts, LV_SYMBOL_OK, wt_font34(), 0, 0, LV_COORD_MAX,
                     LV_TEXT_FLAG_NONE);

#if KISS_NARROW
    // Off the tick's own x on the 3.5in. The unscaled 48 left 36 px between a
    // tick at 28 and its word, so SIGNED stood apart from every other title on
    // the device; 10 is the gap the title keeps to its own cursor.
    const int cx = SX(48) + ts.x + 10;
#else
    // Off the tick's own x, as above. A bare 48 is the 4.3in's margin: on the
    // 5in the tick starts at 77 and the word began at 116, inside it.
    const int cx = SX(48) + ts.x + SX(14);           // where the word starts
#endif
    wt_title_fit(s_scr, SX(752) - cx - (SX(12) + SX(10)));

    lv_obj_t *tick = mk_lbl(LV_SYMBOL_OK, SX(48), SY(18), wt_font34(), OK_COL);
    lv_obj_t *cap = wt_screen_title(s_scr);
    if (!cap) return;
    lv_obj_set_x(cap, cx);
    lv_obj_update_layout(cap);
#if KISS_NARROW
    // ...and centred on the word's line: at the scaled y the 23 px tick sat
    // 4 px below the 14 px capitals beside it.
    {
        lv_obj_update_layout(tick);
        lv_area_t ta, ca;
        lv_obj_get_coords(tick, &ta);
        lv_obj_get_coords(cap, &ca);
        lv_obj_set_y(tick, lv_obj_get_y(tick) + ((ca.y1 + ca.y2) - (ta.y1 + ta.y2)) / 2);
    }
#else
    (void)tick;
#endif

    // The cursor came with the chrome head and was measured off the title's
    // OLD x=48, so it is sitting in the middle of the word now. Moved, not
    // dropped: it is the accent's one appearance on a page head and it belongs
    // to the contract, and the frame this row came from did not know about it.
    lv_obj_t *cur = wt_screen_cursor(s_scr);
    if (cur) lv_obj_set_x(cur, cx + lv_obj_get_width(cap) + SX(12));
}

// The file that was written and the code that proves it, on one row under the
// receipt. Neither wants a card round it: the receipt above is the framed
// thing on this screen, and a frame is how a page says "this is the subject".
// A pair of captions on the baseline says "and these are its details", which
// is what these are.
#define DONE_TAIL_CAP_Y  SY(300)
// 5 px lower on the 3.5in: the "?" ring beside the code is 26 px on a 14 px
// face's 18 px line, and centred on it at the scaled 217 its top met the
// caption's capitals.
#define DONE_TAIL_VAL_Y  (KISS_NARROW ? 222 : SY(326))

static void done_tail(const char *outname)
{
    const int R = SX(752);
    const char *fcap = tr(STR_S_FILE_CAP), *scap = tr(STR_S_SIG_FP_CAP);

    lv_obj_t *fc = wt_lbl(s_scr, fcap, SX(48), DONE_TAIL_CAP_Y,
                          wt_chrome18(fcap), MUT_COL);
    lv_obj_set_style_text_letter_space(fc, 2, 0);

    // The code first, because it decides the lane the filename gets.
    const lv_font_t *cf = wt_font_mono23();
    const int vx = R - sig_pair_w(cf);
    lv_obj_t *sc = wt_lbl(s_scr, scap, 0, DONE_TAIL_CAP_Y, wt_chrome18(scap),
                          MUT_COL);
    lv_obj_set_style_text_letter_space(sc, 2, 0);
    lv_obj_update_layout(sc);
    lv_obj_set_x(sc, R - lv_obj_get_width(sc));
    sig_value_pair(s_scr, vx, DONE_TAIL_VAL_Y, false, cf);
    // In SCREEN coordinates, for the arrival motion to fly the code into.
    s_sig_val_x = vx;
    s_sig_val_y = DONE_TAIL_VAL_Y;
    s_sig_val_f = cf;

    // The guarded face, not a mono rung flat: a card can carry a name this
    // device did not write, and the mono set has no CJK -- a filename outside
    // it would draw a row of placeholder boxes on the one screen a name is
    // read back to a coordinator from.
    //
    // FOLDED to the lane the code leaves, keeping the tail. The reader is
    // checking WHICH file was written and a coordinator export shares its
    // whole head with every other one it made; DOT gave
    // "zzzz-MANY-recipients-export-from-the-c...". Bounded because signed_name
    // clamps to 63 bytes and unbounded at font28 that was ~900px of text laid
    // out on an 800px panel, running off BOTH edges.
    const lv_font_t *nf = wt_chrome23(outname);
    char fold[SD_NAME_LEN + 8];
    wt_name_fold(outname, nf, vx - SX(20) - SX(48), fold, sizeof fold);
    wt_lbl(s_scr, fold, SX(48), DONE_TAIL_VAL_Y, nf, INK_COL);
}

static void done_screen(const char *outname)
{
    lv_obj_t *parent = lv_obj_get_parent(s_scr);
    // EVERY cached child is dropped BEFORE the delete, never after.
    //
    // lv_obj_delete is synchronous and sends LV_EVENT_DELETE as it goes. The
    // slide bar's hold_press_cb answers that event, and it reaches back here
    // through hold_reset -> sign_slide_move, whose first line is
    // `if (s_graph) wt_bundle_hold(s_graph, ...)`. With the assignments after
    // the delete, s_graph is still a non NULL pointer to a child the same
    // delete has already freed, so the guard passes and the read is a use
    // after free -- ASAN, on the Turkish walk:
    //
    //   heap-use-after-free  lv_obj_get_event_count <- wt_bundle_hold
    //     <- sign_slide_move <- hold_reset <- hold_press_cb
    //     <- obj_delete_core <- lv_obj_delete <- glossary_cb
    //   freed by: obj_delete_core, the same lv_obj_delete
    //
    // Nulled first, the guard does what it was written to do. Locale
    // dependent only by accident: it needs the slide to be mid gesture when
    // the page goes, and how long the text is decides that.
    lv_obj_t *dying = s_scr;
    s_scr = NULL; s_sign_lbl = NULL;
    s_graph = NULL; s_graph_cap = NULL; s_locked = NULL;
    s_inert[0] = NULL; s_page_lbl = NULL;
    lv_obj_delete(dying);
    // The subtitle says what the signature COVERS, which is the one thing the
    // screen could not say before: S_DONE_SD_SUB's three instructions moved
    // into the steps strip at the foot, where they are three things again.
    // NO SUBTITLE. This carried "one signature, over the amounts you
    // approved" -- "over" in the sense a signature is over a message, which
    // is not a sense anybody outside cryptography reads. The screen already
    // says SIGNED and the amounts are on the card below it, so the line was
    // spending the most-read row on this screen to restate both, badly.
    // THE SUB LINE IS BACK, and it says the one thing this screen is for. The
    // three steps it replaced -- take the card out / open coordinator /
    // broadcast -- were a numbered strip at the foot with the first badge lit,
    // which spent the bottom of the page teaching a sequence the owner is
    // already halfway through. One sentence at the top, where a screen says
    // what to do next, and the foot gets back to the file and the code.
    mk_screen(parent, sg_word(STR_S_SIGNED_T), sg_word(STR_S_SD_NEXT));
    signed_title_row();

    // ---- what was signed ------------------------------------------------
    //
    // This screen was a tick, a filename and 110px of nothing, on the one page
    // an owner might photograph or read back to somebody. It says what left the
    // keys and where it went, in the same three marks the verify screen used
    // for the same three facts -- so it reads as the receipt for the page
    // before it rather than as a new screen with new words.
    //
    // Every string here already shipped. The amounts are wt_denom_bind, so a
    // tap still flips the whole device between sats and BTC on this screen too.
    // The address is the same fold RECEIVE and the verify screen draw.
    done_summary(SY(112));
    done_tail(outname);

    // S_SAVED_NOTE went with the space it was filling. "saved to the card" sat
    // under a filename ending in .psbt, on a screen whose subtitle already says
    // to take the card back -- the copy rule about restating a value sitting
    // next to it, three times over.
    // No drift-home timer. This screen used to leave on its own after 6s,
    // which read as a crash mid-test and stole a filename the owner was
    // meant to read back to the coordinator. DONE is the only exit; the idle
    // auto-lock still covers a walk-away (the registered close unmounts).
    wt_arrow_action(s_scr, tr(STR_C_DONE), false, true, SX(592), WT_ACTION_Y, SX(160),
                    true, close_cb, NULL);
}

// Every refusal on this screen answers the same second question, and it is the
// one the owner is actually asking: did anything get out. Nothing did on any of
// the three paths -- the signing call returned nothing, or the atomic write
// kept the file that was already there, or the encoder never produced a frame
// -- so the claim is true wherever it is shown, and the screen becomes the
// split pair the rest of the flow uses instead of one line under a title.
// What to DO after a file this device cannot use. Both file failures said what
// was wrong and stopped, which leaves a new owner holding an SD card and a
// reader with no idea which direction to walk. The empty-card screen has taught
// the route all along (S_COORD_SAVE); these two had nothing.
//
// Under the refusal, never inside it: the red note is the verdict and this is
// the way out, and one paragraph carrying both would make the instruction part
// of the bad news.
static void sd_fix_line(void)
{
    // MARKS BEFORE WORDS, which this screen had none of: a red sentence over
    // 250px of nothing was the whole of it. The verdict takes the warning glyph
    // in the STOP colour and the way out takes the card's own mark, so the two
    // halves are told apart before either is read.
    wt_lbl(s_scr, LV_SYMBOL_WARNING, SX(48), SY(142), wt_font28(), STOP_COL);
    wt_lbl(s_scr, WT_ICON_SD, SX(48), SY(202), wt_font28(), MUT_COL);
    wt_note_col(s_scr, tr(STR_S_FIX_SD), SX(96), SY(200), SX(656), SY(120), MUT_COL);
}

static void fail_body(const char *why)
{
    // 174 is the cap a translated string is generated under, twice over plus
    // the blank line. The caption buffer that shipped at 64 was caught by the
    // compiler, not by a screen: a short buffer here would cut a translation
    // mid codepoint at exactly the moment the owner needs to read it.
    char body[384];
    snprintf(body, sizeof body, "%s\n\n%s", why, tr(STR_S_FAIL_SAFE_B));
    wt_body_para(s_scr, body, SY(136));
}

// ---- a signature that exists and has not got out -----------------------
//
// TWO DIFFERENT FAILURES WEAR THE SAME WORDS, and until this screen existed
// they wore the same screen too. "the transaction could not be signed" is a
// dead end: nothing was made, and the only honest way forward is to start
// over. "could not write to the SD card" is not a dead end at all -- the
// signature was made, it is in s_out with its length in s_signed_len, and the
// only thing that went wrong was the last few centimetres to the card. Both
// used to print SIGN FAILED and offer BACK, which threw the signature away and
// charged the owner a second reading of every recipient, a second
// acknowledgement of every caution and a second hold to get the identical
// bytes back. Deterministic signing means the second signature is the same as
// the first, so that price was never about risk. It was about taps, and it was
// the wrong price for a card pulled a moment early.
//
// So this screen says what is true -- the signature is finished and still
// here -- and carries the two ways out of it:
//
//   TRY AGAIN     the same channel, one more time. A reseated card, a card
//                 swapped for one that is not full or write protected.
//   the other way the channel it did not come in by. A card that will not
//                 take the file can be walked around with a QR, and a QR the
//                 encoder will not build can be walked around with a card.
//
// S_FAIL_SAFE_B DOES come to this screen, and the paragraph that used to sit
// here said the opposite for as long as the split existed. It is worth being
// exact, because a screen offering a retry is where the temptation to soften a
// guarantee lives: platform_sd_write_atomic removes its temp file and renames
// the previous file back on every negative return it has, and its one partial
// answer -- the target committed, a stale sidecar left behind -- is a positive
// that both callers take as success. So a write that lands here really did put
// nothing on the card, and the encoder failure lands here before a single
// module has been drawn. "No signature left this signer" is true on every path
// into this screen, and the code above it is the proof that one exists.
//
// THE EXIT SAYS DISCARD, and it is not BACK with a longer word. files_back_cb
// and choose_back_cb both call step_back, which calls the same widgets_drop
// that close_cb does, and widgets_drop wipes s_in, s_out and s_signed_len with
// them. A signature the owner is one tap from sending is destroyed by that tap,
// and the corner of the band it sits in is where every other screen puts a free
// way out -- so the word is the whole of the warning. Recovery goes through
// held_deliver, which touches none of it, and no back handler may carry a
// retry.
static void held_screen(lv_obj_t *parent, const char *why, bool was_qr);

// WHICH CHANNEL THE LAST ATTEMPT USED, which is not the same fact as s_src and
// was read off it for as long as this screen existed. s_src is where the
// TRANSACTION came in by and it never changes; the delivery channel changes the
// moment the owner takes the second route. Scanned in, QR encoder refuses, walk
// around to the card, card refuses: keyed off the source, TRY AGAIN then went
// back to the QR while the screen it is on was reporting a card that failed.
// Set at every attempt, read by both controls.
static bool s_held_qr;

// The name a QR-sourced signature gets when the owner sends it out by card
// instead. There is no source file to derive one from, so the signature names
// itself with the eight hex the SIGNED screen prints -- the one string on the
// page an owner can hold against the file afterwards. The fallback covers the
// case where the fingerprint itself could not be computed, which do_sign_cb
// already treats as survivable.
static const char *held_name(void)
{
    snprintf(s_done_name, sizeof s_done_name, "%s-signed.psbt",
             s_sig_fp[0] ? s_sig_fp : "scanned");
    return s_done_name;
}

static void mo_start(lv_obj_t *parent, size_t sw, bool sd);

// Send the signature already in s_out out by the channel `to_qr` names, and
// land the owner on that channel's finished screen. NOTHING IS RE-SIGNED here
// and nothing may be: these are the same bytes the hold produced, taking a
// route out. A failure here comes straight back to the screen above with the
// new reason, so a second bad card reads as a second bad card rather than as
// a tap that did nothing.
static void held_deliver(bool to_qr)
{
    lv_obj_t *parent = lv_obj_get_parent(s_scr);
    s_held_qr = to_qr;                  // the retry follows the ATTEMPT, not s_src
    if (to_qr) {
        s_qr_sw = s_signed_len;
        qr_out_screen(s_signed_len, false);
        mo_start(lv_obj_get_parent(s_scr), s_signed_len, false);
        return;
    }
    // Mount rather than assume. The card is still mounted on the SD path, where
    // this is a retry and the mount is a no-op; on the QR path it was never
    // wanted and the slot may well be empty, which is its own answer and not a
    // write error.
    if (platform_sd_mount() != 0) {
        held_screen(parent, tr(STR_S_NO_SD), false);
        return;
    }
    // Keyed off s_src, never off s_cur being set: s_cur holds whatever file was
    // last picked, so a QR signed in the same session as an earlier card would
    // otherwise be written under the earlier transaction's name.
    const char *source = s_src == SRC_SD ? s_cur : held_name();
    if (platform_sd_write_signed(source, s_out, s_signed_len,
                                 s_done_name, sizeof s_done_name) < 0) {
        held_screen(parent, tr(STR_S_FAIL_SD_WRITE), false);
        return;
    }
    done_screen(s_done_name);
    mo_start(lv_obj_get_parent(s_scr), s_signed_len, true);
}

static void held_retry_cb(lv_event_t *e)
{
    (void)e;
    held_deliver(s_held_qr);                // the channel that just failed
}

static void held_other_cb(lv_event_t *e)
{
    (void)e;
    held_deliver(!s_held_qr);               // ...and the one that did not
}

static void held_screen(lv_obj_t *parent, const char *why, bool was_qr)
{
    // PASSED, not derived. Every caller knows which channel it just tried and
    // there is no way to work it out from here: the two failures a fresh
    // signature can hit arrive before any delivery has run.
    s_held_qr = was_qr;
    // s_scr is already NULL when qr_out_screen calls this: it tears its own
    // outgoing screen down before it finds out the encoder will not start.
    // Every other caller arrives with a live screen, so the teardown is
    // conditional rather than assumed, and the parent is passed rather than
    // read back off a pointer that may be gone.
    if (s_scr) {
        // EVERY cached child is dropped BEFORE the delete, never after -- see
        // done_screen for the use-after-free this ordering is about.
        lv_obj_t *dying = s_scr;
        s_scr = NULL; s_sign_lbl = NULL;
        s_graph = NULL; s_graph_cap = NULL; s_locked = NULL;
        s_inert[0] = NULL; s_page_lbl = NULL;
        lv_obj_delete(dying);
    }
    // A share only pass signed nothing: its title says the share was added.
    mk_chrome(parent, tr(s_sum.share_only ? STR_S_SHARE_T : STR_S_HELD_T));
    char trail[96];
    snprintf(trail, sizeof trail, "%s / %s", tr(STR_S_T),
             tr(s_src == SRC_SD ? STR_S_FROM_SD : STR_S_SCAN_QR));
    wt_trail(s_scr, WT_ICON_SIGN, trail, false);
    // THE ARTIFACT, FRAMED, and it is doing two jobs. It is the proof of the
    // claim the whole screen rests on -- a sentence saying a signature exists
    // is a sentence, and the code is the thing itself -- and it is the framed
    // element the BARE rule asks every screen to put above its action row. A
    // title, one grey paragraph and a button is the shape that rule rejects,
    // and this screen was exactly that shape when it landed.
    //
    // Conditional, because kiss_psbt_sig_fingerprint can fail and do_sign_cb
    // treats that as survivable. The body below stays under BARE's wall
    // threshold on its own, so the screen without a code is plain rather than
    // reported.
    int by = SY(136);
    if (s_sig_fp[0]) {
        char code[12];
        sig_fp_code(code, sizeof code);
        lv_obj_t *vc = wt_value_card(s_scr, tr(STR_S_SIG_FP_CAP), code,
                                     SX(48), SY(130), SX(704), false);
        lv_obj_update_layout(vc);
        by = SY(130) + lv_obj_get_height(vc) + SY(20);
    }
    char body[384];                        // the cap fail_body uses, same reason
    // S_FAIL_SAFE_B, the same guarantee the failure screen carries, and not a
    // second sentence of its own. It was one for a while -- "the signature is
    // finished and held on this signer" -- and it cost twice over: it was a
    // three line wall with nothing framed beside it, and it would not re-flow
    // onto the 320 wide board, which is a rebuild rather than a narrowing. The
    // card above says the signature exists, in the one form that cannot be
    // read two ways, so the words are free to carry only the guarantee.
    snprintf(body, sizeof body, "%s\n\n%s", why, tr(STR_S_FAIL_SAFE_B));
    wt_body_para_to(s_scr, body, by, WT_CONTENT_BOTTOM);
    // The exit keeps the corner, at the position the kit reserves for a bar
    // that ALSO holds the screen's own actions, and it keeps its destination:
    // abandoning here is the same abandoning fail_screen does, one step back
    // to where the trail says the transaction came from.
    lv_obj_t *quit = wt_arrow_action(s_scr, tr(STR_L_DISCARD), true, false,
                    WT_EXIT_X, WT_ACTION_Y, SX(140), true,
                    s_src == SRC_SD ? files_back_cb : choose_back_cb, NULL);
    lv_obj_t *again = wt_arrow_action(s_scr, tr(STR_C_TRY_AGAIN), false, true,
                                      WT_ACT_X, WT_ACTION_Y, 0, false,
                                      held_retry_cb, NULL);
    // THE SECOND ROUTE IS MEASURED IN, not placed at a constant. It has to be
    // on the band: it was a word action in the content lane first, and the
    // content lane is the one thing this screen cannot spare -- every pixel it
    // took came off the body's budget, and the body is what has to re-flow
    // onto the 320 wide board.
    //
    // A three-control row elsewhere in the app can use a fixed middle slot
    // because its left label is a fixed word. This one's is TRY AGAIN, which
    // is "TENTAR OUTRA VEZ" in European Portuguese -- 20px past a slot at 330,
    // and the overlap gate found it in exactly one locale out of twenty one.
    // A constant here is a constant that is right in English.
    lv_obj_update_layout(again);
    int ox = WT_ACT_X + lv_obj_get_width(again) + 32;
    if (ox < 330) ox = 330;              // ...and never tighter than that row
    lv_obj_t *other = wt_arrow_action(s_scr,
                    tr(s_held_qr ? STR_S_OUT_SD : STR_S_OUT_QR),
                    false, false, ox, WT_ACTION_Y, 0, false, held_other_cb,
                    NULL);
    // AND MEASURED AGAINST THE EXIT AT THE OTHER END, not only against the
    // action it sits beside. Three controls on one band close from both sides:
    // the exit is right-aligned and grows leftwards, this one is left-aligned
    // and grows rightwards, and the word in the corner changed from BACK to
    // DISCARD. ABANDONNER and UTILISER CARTE met in French, DESCARTAR and USAR
    // CARTÃO in European Portuguese, and the overlap gate found both -- two
    // locales out of twenty one, which is what a constant is worth here.
    //
    // The 330 above is an alignment convention and this is a collision, so
    // this wins: the control slides left until it is 24px clear, and no
    // further than 24px off TRY AGAIN. If it cannot fit even there the band is
    // genuinely full and the gate should say so rather than have it hidden.
    lv_obj_update_layout(other);
    lv_area_t qa, oa;
    lv_obj_get_coords(quit, &qa);
    lv_obj_get_coords(other, &oa);
    if (oa.x2 + 24 > qa.x1) {
        int nx = qa.x1 - 24 - lv_obj_get_width(other);
        // Off TRY AGAIN's drawn right edge, not WT_ACT_X plus its box width:
        // on the 3.5in a band action's box starts at the panel edge to widen
        // its target, so the width counted that margin twice and held this
        // control 28 px right of where the gap ends -- onto DISCARD's arrow.
        lv_area_t ga;
        lv_obj_get_coords(again, &ga);
        int floor_x = ga.x2 + 1 + 24;
        if (nx < floor_x) nx = floor_x;
        lv_obj_set_x(other, nx);
    }
}

// The dead end: a hold that produced no signature at all. Everything about
// recovery lives on held_screen above, because there is nothing here to
// recover -- kiss_psbt_sign returned nothing and s_out is untouched.
static void fail_screen(const char *why)
{
    lv_obj_t *parent = lv_obj_get_parent(s_scr);
    // EVERY cached child is dropped BEFORE the delete, never after.
    //
    // lv_obj_delete is synchronous and sends LV_EVENT_DELETE as it goes. The
    // slide bar's hold_press_cb answers that event, and it reaches back here
    // through hold_reset -> sign_slide_move, whose first line is
    // `if (s_graph) wt_bundle_hold(s_graph, ...)`. With the assignments after
    // the delete, s_graph is still a non NULL pointer to a child the same
    // delete has already freed, so the guard passes and the read is a use
    // after free -- ASAN, on the Turkish walk:
    //
    //   heap-use-after-free  lv_obj_get_event_count <- wt_bundle_hold
    //     <- sign_slide_move <- hold_reset <- hold_press_cb
    //     <- obj_delete_core <- lv_obj_delete <- glossary_cb
    //   freed by: obj_delete_core, the same lv_obj_delete
    //
    // Nulled first, the guard does what it was written to do. Locale
    // dependent only by accident: it needs the slide to be mid gesture when
    // the page goes, and how long the text is decides that.
    lv_obj_t *dying = s_scr;
    s_scr = NULL; s_sign_lbl = NULL;
    s_graph = NULL; s_graph_cap = NULL; s_locked = NULL;
    s_inert[0] = NULL; s_page_lbl = NULL;
    lv_obj_delete(dying);
    mk_chrome(parent, tr(STR_S_FAIL_T));
    char trail[96];
    snprintf(trail, sizeof trail, "%s / %s", tr(STR_S_T),
             tr(s_src == SRC_SD ? STR_S_FROM_SD : STR_S_SCAN_QR));
    wt_trail(s_scr, WT_ICON_SIGN, trail, false);
    fail_body(why);
    // BACK goes where the trail two lines above says the owner came from, and
    // that is the whole of the fix. This was close_cb: the one refusal in the
    // flow that answered a failure by unmounting the card and dropping the
    // owner on the home screen. Both SD refusals that read the card already
    // step back a single screen, so a PSBT that would not parse cost one tap
    // and a PSBT that would not sign cost the entire trip back in through
    // SIGN, the card, the list and the page it was on. Nothing about a failed
    // signature earns a longer walk back than a failed read.
    //
    // Neither handler is the looser one for secrets: step_back calls the same
    // widgets_drop that close_cb does, so the transaction and its workspace
    // are wiped on both, and only the destination differs. The SD side leaves
    // the card mounted and s_keep_page returns the list to the page it was
    // read from; the QR side unmounts, because that path never wanted a card.
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(592), WT_ACTION_Y, SX(160),
                    true, s_src == SRC_SD ? files_back_cb : choose_back_cb,
                    NULL);
}

// Spending from receive index N proves N was used: record it so the Receive
// screen hands out a fresh address next time (reuse guard). Best effort: only
// the inputs KISS could show; the coordinator remains the source of truth.
static void mark_used_receives(void)
{
    wpsbt_details_t det;
    if (kiss_psbt_details(&det) != 0)
        return;
    uint8_t fp[4];
    kiss_ui_last_fp(fp);
    kiss_usage_batch_begin();            // one NVS commit per spend, not per input
    for (uint32_t i = 0; i < det.n_in; i++)
        // Another signer's input in a shared send has no path of ours, and
        // its zeroed fields would mark our receive index 0 as used.
        if (det.ins[i].change == 0 && !det.ins[i].foreign) {  // 0 = receive branch
            // key by THIS input's own type, not the current Settings type: we
            // sign native/nested/legacy regardless of the setting, and Receive
            // buckets the guard per type, so a mismatch would mark the wrong one
            int sc = det.ins[i].purpose == 44 ? WSCRIPT_LEGACY
                   : det.ins[i].purpose == 49 ? WSCRIPT_NESTED : WSCRIPT_NATIVE;
            kiss_usage_mark(fp, s_sum.testnet ? 1 : 0, sc, det.ins[i].index);
        }
    kiss_usage_batch_end();
}

// Every destination this signature actually pays, recorded so the next spend to
// the same payee can say so. AFTER the signature exists, never at load: a
// transaction the owner read and walked away from is not a payment, and a
// refused one is not either.
//
// Change is skipped. It is ours by re-derivation, the screen already labels it,
// and a change address the owner sees twice is a reuse problem rather than a
// payee they know.
static void mark_paid_recipients(void)
{
    kiss_payee_batch_begin();            // one NVS commit per spend, not per payee
    for (int i = 0; i < (int)s_sum.n_out && i < WPSBT_MAX_OUTS; i++)
        if (!s_sum.outs[i].is_change)
            kiss_payee_mark(s_sum.outs[i].addr);
    kiss_payee_batch_end();
}

// How long the reveal is on the glass before the exit screen replaces it.
//
// The graph spends the whole flow claiming that a strand in the accent means a
// signature exists, and this is the one moment that claim is discharged. It is
// worth a beat. Not a fake progress bar and not a pause pretending work is
// still happening -- the work is done, and this is the answer being shown for
// long enough to read before the screen changes underneath it.
//
// 700 was not long enough to be that. libwally returns in a few milliseconds,
// so SIGNING was never legible and the reward for holding a button for 1200ms
// was the bar disappearing, followed by the screen. 1600 with the crossing
// below inside it is about a second of settled answer -- reported from the
// bench as "it happens too fast after the hold bar is full", which is the only
// instrument that can measure this.
#define REVEAL_MS 1600
// The signature crossing the input strands. Inside REVEAL_MS, not added to it,
// so it may grow up to that and no further.
//
// 900, not 520. The crossing is the one moment on this device that says a
// signature now exists, and at 520 it was over before the eye that had just
// left the slider had arrived -- reported from the bench as wanting it slower.
// 900 leaves ~700ms of settled frame inside REVEAL_MS, which is what the 1600
// was raised to buy in the first place.
#define REVEAL_TRAVEL_MS 900
// The address card under the graph. One mono23 line plus the compare caption,
// centred as a block: 29 + 6 + 18 is 53, and 66 gives it the same breathing
// room RECEIVE's 114 gives two lines of the same type.
// 74, not 66: the address inside it is mono28 now (see verify_screen), and a
// 34px line, 6 of air and a 17px caption is 57 -- centred in 66 that left 4px
// top and bottom, which reads as a line jammed into a box. The card starts at
// 316 and WT_CONTENT_BOTTOM is 398, so the extra 8 is room the screen had.
// 82, up from 74. The card centres a mono28 fold (32) over its caption with 6
// between, and the top clamp at 8 left the caption 28px -- one pixel under a
// font23 line, so "compare the lit characters" was set at font14 on the screen
// a signature is authorised from.
//
// The card sits at ay+16 = 316, so 316 + 82 is EXACTLY WT_CONTENT_BOTTOM. That
// is legal and it is also the end of the road: nothing in this band may grow
// after this without moving ay.
#define ADDR_CARD_H SY(82)

// ---- the arrival motion (both exit screens) --------------------------------
//
// The transaction resolving into the thing you can check. A ribbon of the
// signed PSBT settles top down out of noise, the signature's code locks under
// it, a line above says what the device did with the bytes and a sentence
// below says what the code is -- and all of it hands over to the screen
// underneath.
//
// ONE timer drives all of it and every state is a function of ELAPSED MS
// rather than of ticks. The P4 repaints a full screen in about 130ms, so a
// tick counted wave would run at a different speed on the panel than in the
// simulator; late ticks make this one coarser and never longer.
//
// Per character colour without 200 objects. The faces are fixed pitch, so
// three labels at ONE origin, each space padded where a character is not its
// colour, compose into exactly the per span picture the reference draws --
// 4 rows x 3, plus a tick, a status line, a sentence and two for the code, is
// 17 labels rather than one per character. They take lv_label_set_text_static
// into buffers that live in BSS, so a re-roll every 90ms allocates nothing.
//
// DECIDED: the block is FOUR rows, not fourteen. Nobody reads base64, so it
// is the TEXTURE the code comes out of and never something to read, and
// fourteen rows of it was a wall the eye had to get past before the one
// checkable thing on the page arrived. Four says the same in 600ms, and the
// room that buys goes to a line saying what the device did with the bytes
// and one sentence saying what the code is. The beat moves with it: the code
// is fully locked at 1.7s, the handover starts at 2.2 and the overlay is
// gone by 3.2, against 1.9 / 3.1 / 4.0 before.
//
// And no lv_anim, and no opacity on the container. Fading a parent puts LVGL
// on the layer path, and this parent covers the whole 800x480: 768KB of
// composite against a 126KB heap. A label carries its own opa without a
// layer, and the timer is already running.

#define MO_ROWS       4
#define MO_COLS      46
#define MO_CELLS     (MO_ROWS * MO_COLS)
#if KISS_NARROW
// The 3.5in keeps the block's type at 14 px and gives it that face's own line
// pitch. Scaled, the rows were 13 apart under a 17 px line, so each row's
// descenders sat on the capitals below and four lines read as one smear; the
// status line also sat 3 px over the first row. The stack is 16 px taller
// and still centred on the same band.
#define MO_TOP        80
#define MO_LINE       17
#define MO_LBL_Y      54
#define MO_CODE_Y    162
#define MO_LINE_Y    204
#else
#define MO_TOP      SY(118)          // the block's rows: 118, 138, 158, 178
#define MO_LINE      SY(20)          // ...and the pitch between them
#define MO_LBL_Y     SY(88)          // the status line, centred, above the block
#define MO_CODE_Y   SY(226)          // the code, centred, below it
#define MO_LINE_Y   SY(292)          // ...and the one sentence about the code
#endif

// Every number below is the reference at its approved speed, in absolute ms.
#define MO_TICK       33
#define MO_FLIP       90         // an unlocked cell re-rolls this often
#define MO_WAVE      600         // the lock front, first row to last
#define MO_FLASH     170         // accent, before a locked cell settles
#define MO_CODE_T0   700         // the first character of the code locks
#define MO_CODE_GAP  120         // ...and the rest, one at a time
#define MO_LBL_DONE (MO_WAVE + 250)  // the status line flips to its done form
#define MO_SENT_T0  1500         // the sentence arrives
#define MO_SENT_IN   300         // ...over this long
#define MO_HAND     2200         // the block lifts, the code starts travelling
#define MO_TRAVEL    578         // ...and lands
#define MO_FADE      380         // the overlay dissolves off the exit screen
#define MO_END      (MO_HAND + MO_TRAVEL + MO_FADE)

static struct {
    lv_obj_t *ovl;
    lv_obj_t *row[MO_ROWS][3];       // dim scramble / accent flash / settled
    lv_obj_t *lbl;                   // the status line's words
    lv_obj_t *mark;                  // ...and the tick that joins them
    lv_obj_t *sent;                  // the one sentence under the code
    lv_obj_t *code[2];               // scrambling, and locked
    lv_timer_t *tmr;
    uint32_t  t0;
    uint32_t  flip;                  // when the unlocked cells last re-rolled
    uint32_t  rng;
    bool      sd;                    // the bytes went to the card, not a QR
    bool      lbl_done;              // the status line has flipped
    bool      sent_in;               // ...and the sentence is all the way up
    int       code_n;
    int       code_x0, code_y0;      // where the code starts its travel
    bool      row_still[MO_ROWS];    // this row has settled; stop repainting it
    bool      handed;                // the handover has been done once
    bool      swapped;               // ...and the code is at its target rung
} s_mo;

static char    s_mo_b64[MO_CELLS + 1];
static uint8_t s_mo_jit[MO_CELLS];               // where in its row's band a cell locks
static char    s_mo_buf[MO_ROWS][3][MO_COLS + 1];
static char    s_mo_code_src[16];
static char    s_mo_code_buf[2][16];

// Cosmetic only, so an LCG rather than the TRNG: this picks which glyph a
// cell shows while it is still noise, and spending real entropy on that would
// be 644 draws every 122ms for nothing.
static char mo_glyph(void)
{
    static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                              "abcdefghijklmnopqrstuvwxyz0123456789+/";
    s_mo.rng = s_mo.rng * 1103515245u + 12345u;
    return B64[(s_mo.rng >> 16) & 63];
}

static void mo_stop(void)
{
    if (s_mo.tmr) { lv_timer_delete(s_mo.tmr); s_mo.tmr = NULL; }
    // ASYNC. The commonest way this is reached is a press, and mo_skip_cb runs
    // inside the overlay's own event dispatch -- deleting the object LVGL is
    // still walking is the one thing that cannot be done here.
    if (s_mo.ovl) { lv_obj_delete_async(s_mo.ovl); s_mo.ovl = NULL; }
    // The signed transaction in plain text, gone with the picture that drew
    // it. Not secret -- it leaves by QR or on the card -- but widgets_drop
    // wipes the bytes it came from and a copy that outlived them would make
    // that wipe a half measure.
    kiss_wipe(s_mo_b64, sizeof s_mo_b64);
    kiss_wipe(s_mo_buf, sizeof s_mo_buf);
    kiss_wipe(s_mo_code_src, sizeof s_mo_code_src);
    kiss_wipe(s_mo_code_buf, sizeof s_mo_code_buf);   // the rows drawn from it
}

// The overlay can also go with its parent (the idle auto-lock tears the whole
// screen down), and the timer would then be writing into freed labels.
static void mo_gone_cb(lv_event_t *e)
{
    (void)e;
    s_mo.ovl = NULL;
    if (s_mo.tmr) { lv_timer_delete(s_mo.tmr); s_mo.tmr = NULL; }
    kiss_wipe(s_mo_b64, sizeof s_mo_b64);
    kiss_wipe(s_mo_buf, sizeof s_mo_buf);
    kiss_wipe(s_mo_code_src, sizeof s_mo_code_src);
    kiss_wipe(s_mo_code_buf, sizeof s_mo_code_buf);
}

// DECIDED: any press anywhere ends the motion at once, and nothing ever waits
// on it. The exit screen is already built and DONE is already live underneath
// -- the motion is drawn OVER a finished screen rather than in front of one
// being prepared, so a skip is a delete and not a fast forward. Same rule the
// drift-home timer was deleted for: a filename an owner is reading back must
// never be mid scramble, and a screen that will not let go reads as a crash.
static void mo_skip_cb(lv_event_t *e)
{
    (void)e;
    mo_stop();
}

// 138 bytes is exactly 184 base64 characters, which is exactly the block: 4
// rows of 46, and no padding character anywhere in it.
#define MO_B64_BYTES 138

// DECIDED: the motion draws the REAL s_out base64 and the REAL s_sig_fp, never
// invented bytes. A motion that scrambles plausible looking characters and
// resolves to something else is a lie told by the one screen whose whole job
// is to hand back something checkable, and an owner who photographed the frame
// and compared it would find it. The first row genuinely reads cHNidP8B.
static bool mo_fill_b64(size_t sw)
{
    static char enc[MO_CELLS + 8];
    const size_t n = sw < MO_B64_BYTES ? sw : MO_B64_BYTES;
    if (!n || qrt_b64_encode(s_out, n, enc, sizeof enc) != 0) return false;
    const size_t len = strlen(enc);
    if (!len) return false;
    // A transaction shorter than 138 bytes repeats rather than gains
    // characters nothing signed. There is no such PSBT in practice -- the
    // smallest single-input spend is several KB -- and repeating is the only
    // answer here that stays true. The ribbon asks for less of the
    // transaction than the old block did, so this branch is further from
    // being reachable than it was, not closer.
    for (int i = 0; i < MO_CELLS; i++) s_mo_b64[i] = enc[(size_t)i % len];
    s_mo_b64[MO_CELLS] = 0;
    kiss_wipe(enc, sizeof enc);
    return true;
}

static lv_obj_t *mo_lbl(const char *buf, int x, int y, const lv_font_t *f,
                        lv_color_t col, int ls)
{
    lv_obj_t *l = lv_label_create(s_mo.ovl);
    lv_label_set_text_static(l, buf);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, col, 0);
    lv_obj_set_style_text_letter_space(l, ls, 0);
    lv_obj_set_pos(l, x, y);
    return l;
}

// The slide's label after the gesture is spent: SIGNING, then SIGNED. The kit
// picked its face for the words it shows while being dragged, so a later word
// the mono set cannot draw (SIGNÉE) takes the sans face the kit would have
// used. Nothing is under the finger by now, so the swap cannot move a track.
static void sign_lbl_say(const char *txt)
{
    if (!s_sign_lbl) return;
    if (lv_obj_get_style_text_font(s_sign_lbl, LV_PART_MAIN) == wt_font_mono23() &&
        wt_chrome23(txt) != wt_font_mono23())
        lv_obj_set_style_text_font(s_sign_lbl, wt_font23(), 0);
    lv_label_set_text(s_sign_lbl, txt);
}

// mono14 where the words fit the mono set, and the guarded sans rung where
// they do not. The kit exports no guard at 14 -- wt_chrome18 is the lowest --
// but the mono faces are ONE ASCII-only set, so the 18 guard answers exactly
// the question being asked and only the rung it hands back needs correcting.
// This is the same fall mo_cap_line made when a translated caption left the
// mono set, asked once instead of by comparing four font pointers.
static const lv_font_t *mo_lbl_font(const char *s)
{
    const lv_font_t *g = wt_chrome18(s);
    return g == wt_font_mono18() ? wt_font_mono14() : g;
}

// Which of the four status strings this run wears. The words are the step
// strip's -- the card, or the square -- because that is what the owner is
// about to be handed, and BIP174 lives in the [ ? ] panel where somebody has
// asked for it.
static int mo_lbl_key(bool done)
{
    if (done) return s_mo.sd ? STR_S_MO_WRITTEN_SD : STR_S_MO_WRITTEN_QR;
    return s_mo.sd ? STR_S_MO_WRITING_SD : STR_S_MO_WRITING_QR;
}

// The status line, centred on the 800 lane as a PAIR: a tick and the words, or
// the words on their own.
//
// Two objects and not one string, because the mono faces are built 0x20-0x7E
// and carry no symbol at all -- LV_SYMBOL_OK inside one of them draws LVGL's
// placeholder box, and kiss_theme.h names that as the failure that survives
// every gate and is found on glass. The kit splits a mark off its words for
// the same reason everywhere else.
static void mo_lbl_set(const char *txt, lv_color_t col, bool tick)
{
    if (!s_mo.lbl) return;
    const lv_font_t *f = mo_lbl_font(txt);
    lv_point_t sz, ms = { 0, 0 };
    lv_text_get_size(&sz, txt, f, 2, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int w = sz.x, mw = 0;
    if (tick) {
        lv_text_get_size(&ms, LV_SYMBOL_OK, wt_font14(), 0, 0, LV_COORD_MAX,
                         LV_TEXT_FLAG_NONE);
        mw = ms.x + 10;                       // mark_draw's own gap, at 14
        w += mw;
    }
    const int x = (SCREEN_W - w) / 2;
    lv_label_set_text_static(s_mo.lbl, txt);
    lv_obj_set_style_text_font(s_mo.lbl, f, 0);
    lv_obj_set_style_text_color(s_mo.lbl, col, 0);
    lv_obj_set_pos(s_mo.lbl, x + mw, MO_LBL_Y);
    if (!s_mo.mark) return;
    if (!tick) { lv_obj_add_flag(s_mo.mark, LV_OBJ_FLAG_HIDDEN); return; }
    lv_obj_remove_flag(s_mo.mark, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_text_color(s_mo.mark, col, 0);
    // Centred on the WORDS' line box. Two faces at two heights sharing a y
    // floats one of them, which is the whole reason mark_draw exists.
    lv_obj_set_pos(s_mo.mark, x, MO_LBL_Y + (sz.y - ms.y) / 2);
}

// ---- the tick -------------------------------------------------------------

static void mo_paint_block(uint32_t t)
{
    const int row_ms = MO_WAVE / MO_ROWS;
    const bool flip = (t - s_mo.flip) >= MO_FLIP;
    if (flip) s_mo.flip = t;

    // No HOLE any more. The old block was fourteen rows deep with the code
    // standing in the middle of it, and the cells behind it were cleared so
    // the code read as having come OUT of the block rather than as sitting on
    // top of noise. At four rows the code has a line of its own underneath,
    // so there is nothing for it to stand in front of and nothing to clear.
    for (int r = 0; r < MO_ROWS; r++) {
        if (s_mo.row_still[r]) continue;
        bool still = true;
        for (int c = 0; c < MO_COLS; c++) {
            const int i = r * MO_COLS + c;
            // The front moves BY ROW, with the jitter scattering each cell
            // inside a band 1.6 rows deep -- so it reads as a front coming
            // down rather than as text being typed left to right.
            const uint32_t lock = (uint32_t)(r * row_ms) +
                                  (uint32_t)s_mo_jit[i] * row_ms * 13 / 1000;
            if (t < lock) {
                if (flip) s_mo_buf[r][0][c] = mo_glyph();
                s_mo_buf[r][1][c] = ' ';
                s_mo_buf[r][2][c] = ' ';
                still = false;
            } else {
                const bool hot = (t - lock) < MO_FLASH;
                s_mo_buf[r][0][c] = ' ';
                s_mo_buf[r][1][c] = hot ? s_mo_b64[i] : ' ';
                s_mo_buf[r][2][c] = hot ? ' ' : s_mo_b64[i];
                if (hot) still = false;
            }
        }
        for (int k = 0; k < 3; k++)
            lv_label_set_text_static(s_mo.row[r][k], s_mo_buf[r][k]);
        // A settled row is written once more and then left alone. Without
        // this the whole block invalidates on every tick for the rest of the
        // motion, which on the panel is the difference between a wave and a
        // slideshow.
        s_mo.row_still[r] = still;
    }
}

static void mo_paint_code(uint32_t t)
{
    if (!s_mo.code_n) return;
    for (int c = 0; c < s_mo.code_n; c++) {
        const bool gap  = s_mo_code_src[c] == ' ';
        const bool done = t >= (uint32_t)(MO_CODE_T0 + c * MO_CODE_GAP);
        s_mo_code_buf[0][c] = done || gap ? ' ' : mo_glyph();
        s_mo_code_buf[1][c] = done ? s_mo_code_src[c] : ' ';
    }
    lv_label_set_text_static(s_mo.code[0], s_mo_code_buf[0]);
    lv_label_set_text_static(s_mo.code[1], s_mo_code_buf[1]);
}

// The status line flips ONCE, a quarter second after the block has settled:
// it spends the wave saying what the device is doing with the bytes and the
// rest of the motion saying it is done.
//
// WT_OK and never the accent. A done state is status semantics, so it keeps
// its green on every theme -- the same rule the [ ? ] panel's verdict tick is
// dropped out of the accent flag for.
static void mo_paint_lbl(uint32_t t)
{
    if (s_mo.lbl_done || t < MO_LBL_DONE) return;
    s_mo.lbl_done = true;
    mo_lbl_set(tr(mo_lbl_key(true)), OK_COL, true);
}

// The sentence comes UP rather than switching on. By 1500 the code is locked
// and the eye is on it, and a line appearing whole beside a settled screen
// reads as a glitch. One label's own opa, never the container's -- see the
// note above the constants for why a parent may not carry one.
static void mo_paint_sent(uint32_t t)
{
    if (s_mo.sent_in || !s_mo.sent || t < MO_SENT_T0) return;
    const uint32_t d = t - MO_SENT_T0;
    s_mo.sent_in = d >= MO_SENT_IN;
    lv_obj_set_style_opa(s_mo.sent, s_mo.sent_in ? LV_OPA_COVER :
                         (lv_opa_t)(LV_OPA_COVER * d / MO_SENT_IN), 0);
}

// The block drops back to a tenth and lifts 8px, the two lines go, and the
// code flies into the row that will hold it. LVGL cannot scale text, so the
// reference's shrink is a travel plus a font swap at arrival -- the two the
// handoff names, and the one it calls better.
static void mo_handover(uint32_t t)
{
    if (!s_mo.handed) {
        s_mo.handed = true;
        for (int r = 0; r < MO_ROWS; r++)
            for (int k = 0; k < 3; k++) {
                lv_obj_set_style_opa(s_mo.row[r][k], LV_OPA_10, 0);
                lv_obj_set_y(s_mo.row[r][k], MO_TOP + r * MO_LINE - SY(8));
            }
        if (s_mo.lbl)  lv_obj_set_style_opa(s_mo.lbl,  LV_OPA_TRANSP, 0);
        if (s_mo.mark) lv_obj_set_style_opa(s_mo.mark, LV_OPA_TRANSP, 0);
        if (s_mo.sent) lv_obj_set_style_opa(s_mo.sent, LV_OPA_TRANSP, 0);
        if (s_mo.code[0]) lv_obj_set_style_opa(s_mo.code[0], LV_OPA_TRANSP, 0);
    }
    if (!s_mo.code[1] || !s_sig_val_f) return;

    // The rung swaps at the START of the travel, not at the end of it.
    //
    // The handoff names two ways to do a shrink LVGL cannot do: travel plus a
    // font swap at arrival, or a fade. Swapping at arrival was tried and it
    // leaves the screen: mono34 is 234px of code, the row it is aiming at
    // starts at 578, and 578 + 234 is 812 on an 800px panel -- the code
    // overhangs the right bezel for the whole of the travel and then snaps
    // narrow. Same two elements, same travel; only the moment the rung
    // changes moved, and it moved to the one frame where the block is already
    // dropping to a tenth and nothing else on the glass is still.
    if (!s_mo.swapped) {
        s_mo.swapped = true;
        lv_obj_set_style_text_font(s_mo.code[1], s_sig_val_f, 0);
        // ...and the TRACKING with it. The motion sets the code at 6 to give
        // it presence at font34; the row it lands in is a plain wt_lbl at 0,
        // and arriving one letter space wide of it drew the code twice,
        // visibly doubled, for the whole of the dissolve.
        lv_obj_set_style_text_letter_space(s_mo.code[1], 0, 0);
        lv_point_t sz;
        lv_text_get_size(&sz, s_mo_code_src, s_sig_val_f, 0, 0, LV_COORD_MAX,
                         LV_TEXT_FLAG_NONE);
        // Re-centred on the swap so the code does not jump sideways before it
        // has started moving: it was centred at font34 and has to stay centred
        // at the new one.
        s_mo.code_x0 = (SCREEN_W - sz.x) / 2;
        s_mo.code_y0 += (lv_font_get_line_height(wt_font_mono34()) -
                         lv_font_get_line_height(s_sig_val_f)) / 2;
    }

    const uint32_t d = t - MO_HAND;
    if (d < MO_TRAVEL) {
        // Ease out, the reference's own shape: fast off the mark, settling
        // into the row rather than arriving at speed.
        const int32_t p = (int32_t)(d * 1000 / MO_TRAVEL);
        const int32_t inv = 1000 - p;
        const int32_t e = 1000 - inv * inv * inv / 1000000;
        lv_obj_set_pos(s_mo.code[1],
                       s_mo.code_x0 + (s_sig_val_x - s_mo.code_x0) * e / 1000,
                       s_mo.code_y0 + (s_sig_val_y - s_mo.code_y0) * e / 1000);
    } else {
        lv_obj_set_pos(s_mo.code[1], s_sig_val_x, s_sig_val_y);
    }
}

static void mo_tick(lv_timer_t *tm)
{
    (void)tm;
    if (!s_mo.ovl) { mo_stop(); return; }
    const uint32_t t = lv_tick_elaps(s_mo.t0);

    if (t < MO_HAND) {
        mo_paint_block(t);
        mo_paint_code(t);
        mo_paint_lbl(t);
        mo_paint_sent(t);
        return;
    }
    mo_handover(t);
    if (t < MO_HAND + MO_TRAVEL) return;

    const uint32_t f = t - MO_HAND - MO_TRAVEL;
    if (f >= MO_FADE) { mo_stop(); return; }

    // The exit screen is fully painted underneath; dissolving this off it IS
    // the screen fading in, and it costs one bg_opa plus one opa per label
    // instead of a full screen composite buffer.
    const lv_opa_t o = (lv_opa_t)(LV_OPA_COVER -
                                  LV_OPA_COVER * f / MO_FADE);
    lv_obj_set_style_bg_opa(s_mo.ovl, o, 0);
    for (int r = 0; r < MO_ROWS; r++)
        for (int k = 0; k < 3; k++)
            lv_obj_set_style_opa(s_mo.row[r][k],
                                 (lv_opa_t)(LV_OPA_10 * o / LV_OPA_COVER), 0);
    if (s_mo.code[1]) lv_obj_set_style_opa(s_mo.code[1], o, 0);
}

// Started by finish_sign_cb only, never by the two screen builders: BACK out
// of the signature panel rebuilds whichever screen it came from, and a motion
// that replayed there would scramble a filename somebody had gone to read the
// explainer about.
static void mo_start(lv_obj_t *parent, size_t sw, bool sd)
{
    lv_memzero(&s_mo, sizeof s_mo);
    s_mo.rng = lv_tick_get() | 1u;
    // The CHANNEL, not the source. A signature scanned in and then written to
    // a card is on the card, and that is what the status line has to say.
    s_mo.sd  = sd;
    if (!mo_fill_b64(sw)) return;

    for (int i = 0; i < MO_CELLS; i++) s_mo_jit[i] = (uint8_t)(mo_glyph() & 0x7F);

    s_mo.ovl = lv_obj_create(parent);
    lv_obj_remove_style_all(s_mo.ovl);
    lv_obj_set_size(s_mo.ovl, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(s_mo.ovl, 0, 0);
    lv_obj_set_style_bg_color(s_mo.ovl, WT_BG, 0);
    lv_obj_set_style_bg_opa(s_mo.ovl, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_mo.ovl, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_mo.ovl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_mo.ovl, mo_skip_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_mo.ovl, mo_gone_cb, LV_EVENT_DELETE, NULL);
    lv_obj_move_foreground(s_mo.ovl);
    // DECOR, so the screen walk measures the page underneath rather than one
    // frame of this. See oc_collect: a decor container takes its subtree.
    wt_mark_decor(s_mo.ovl);

    // font14 for the block, and it is not the rule being broken: nobody reads
    // base64. It is the TEXTURE the code comes out of, and at a readable rung
    // 46 characters across would be a wall of letters where the reference has
    // a field of them.
    const lv_font_t *bf = wt_font_mono14();
    lv_point_t sz;
    lv_text_get_size(&sz, s_mo_b64, bf, 1, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    const int bx = (SCREEN_W - sz.x / MO_ROWS) / 2;
    for (int r = 0; r < MO_ROWS; r++) {
        for (int c = 0; c < MO_COLS; c++) s_mo_buf[r][0][c] = mo_glyph();
        lv_memset(s_mo_buf[r][1], ' ', MO_COLS);
        lv_memset(s_mo_buf[r][2], ' ', MO_COLS);
        for (int k = 0; k < 3; k++) s_mo_buf[r][k][MO_COLS] = 0;
        const int y = MO_TOP + r * MO_LINE;
        s_mo.row[r][0] = mo_lbl(s_mo_buf[r][0], bx, y, bf, WT_DIM, 1);
        s_mo.row[r][1] = mo_lbl(s_mo_buf[r][1], bx, y, bf, wt_accent(), 1);
        s_mo.row[r][2] = mo_lbl(s_mo_buf[r][2], bx, y, bf, MUT_COL, 1);
    }

    // The code, on a line of its own under the ribbon rather than inside it.
    if (s_sig_fp[0]) {
        sig_fp_code(s_mo_code_src, sizeof s_mo_code_src);
        s_mo.code_n = (int)strlen(s_mo_code_src);
        const lv_font_t *cf = wt_font_mono34();
        lv_text_get_size(&sz, s_mo_code_src, cf, 6, 0, LV_COORD_MAX,
                         LV_TEXT_FLAG_NONE);
        s_mo.code_x0 = (SCREEN_W - sz.x) / 2;
        s_mo.code_y0 = MO_CODE_Y;
        for (int k = 0; k < 2; k++) {
            lv_memset(s_mo_code_buf[k], ' ', (size_t)s_mo.code_n);
            s_mo_code_buf[k][s_mo.code_n] = 0;
        }
        // The scramble in the accent at a quarter, which is the reference's
        // dim orange without adding a colour to the palette.
        s_mo.code[0] = mo_lbl(s_mo_code_buf[0], s_mo.code_x0, s_mo.code_y0,
                              cf, wt_accent(), 6);
        lv_obj_set_style_opa(s_mo.code[0], LV_OPA_30, 0);
        s_mo.code[1] = mo_lbl(s_mo_code_buf[1], s_mo.code_x0, s_mo.code_y0,
                              cf, wt_accent(), 6);
    }

    // DECIDED: the status line says what the device DID with the bytes, in
    // the words of the step strip -- the card, or the square. That is the one
    // thing an owner standing here wants confirmed, and it is checkable
    // against the screen underneath rather than a claim only this overlay
    // makes. BIP174 is what the old caption spent its line on; the term has a
    // home in the [ ? ] panel, where somebody has asked for it.
    //
    // The tick is built now and hidden, so the flip at 850ms is two style
    // writes rather than an object arriving on a settled screen -- and it is
    // built off wt_font14, the Latin face that actually carries the symbol
    // range, while the words take the mono rung beside it.
    s_mo.mark = mo_lbl(LV_SYMBOL_OK, 0, MO_LBL_Y, wt_font14(), OK_COL, 0);
    s_mo.lbl  = mo_lbl("", 0, MO_LBL_Y, wt_font_mono14(), WT_DIM, 2);
    mo_lbl_set(tr(mo_lbl_key(false)), WT_DIM, false);

    // DECIDED: ONE sentence, in sans, under the code, and no per character
    // roll on it. The old caption rolled two mono lines a character at a time
    // and that is a second thing moving while the code is still locking -- the
    // eye was given two subjects and only one of them is checkable. This line
    // is still, and it arrives after the code has settled.
    //
    // ONLY where there is a code for it to be about: the fingerprint can
    // fail, do_sign_cb treats that as survivable, and both exit screens
    // simply omit the aid rather than explaining a missing one.
    if (s_sig_fp[0]) {
        const char *st = tr(STR_S_MO_SENT);
        // Capped at the 23 rung by the budget it is given. The code above it
        // is mono34 and a font28 line underneath competes with it instead of
        // captioning it, so the box is exactly one line of 23 -- measured in
        // the ACTIVE locale's face, which is taller in ja, ko and zh.
        const lv_font_t *sf = wt_body_font(st, SX(704),
                                  lv_font_get_line_height(wt_font23()));
        s_mo.sent = mo_lbl(st, SX(48), MO_LINE_Y, sf, MUT_COL, 0);
        lv_obj_set_width(s_mo.sent, SX(704));
        lv_label_set_long_mode(s_mo.sent, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(s_mo.sent, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_opa(s_mo.sent, LV_OPA_TRANSP, 0);
    }

    s_mo.t0  = lv_tick_get();
    s_mo.tmr = lv_timer_create(mo_tick, MO_TICK, NULL);
}

static void finish_sign_cb(lv_timer_t *t)
{
    lv_timer_delete(t);
    s_finish_tmr = NULL;
    const size_t sw = s_signed_len;
    if (s_src == SRC_QR) {                       // came by QR: goes back by QR
        s_qr_sw = sw;
        qr_out_screen(sw, false);
        mo_start(lv_obj_get_parent(s_scr), sw, s_src != SRC_QR);
        return;
    }
    // Keep any different existing export intact. On conflict, retain this
    // signature in RAM and offer the same retry/QR recovery as a write failure.
    int rc = platform_sd_write_signed(s_cur, s_out, sw,
                                      s_done_name, sizeof s_done_name);
    if (rc < 0) {
        // NOT fail_screen: the signature exists. held_screen keeps it and
        // offers the card again or a QR instead.
        held_screen(lv_obj_get_parent(s_scr), tr(STR_S_FAIL_SD_WRITE), false);
        return;
    }
    done_screen(s_done_name);
    // AFTER the screen, never instead of it: the motion is drawn over a
    // finished page, so a skip is a delete and DONE was live the whole time.
    mo_start(lv_obj_get_parent(s_scr), sw, s_src != SRC_QR);
}

// Everything after a signature exists, whoever made it: the fingerprint of
// it, the marks, the reveal, and the hand-off to the QR or the card.
static void sign_succeeded(size_t sw)
{
    // Fingerprint the signature now, while the bytes are in hand, for both exit
    // screens. On the (unexpected) failure path it is left empty and the screens
    // just omit the aid.
    if (kiss_psbt_sig_fingerprint(s_out, sw, s_sig_fp) != 0)
        s_sig_fp[0] = 0;
    // A share only pass spends nothing and pays nobody yet: the marks wait for
    // the pass that signs.
    if (!s_sum.share_only) {
        mark_used_receives();
        mark_paid_recipients();
    }
    // Every input at once, which is what actually happened: one libwally call
    // signed all of them and there was never a per coin moment to show. Not
    // on a shared send, where some inputs are other signers' and stay
    // unsigned, nor on a share only pass, which signs none: the reveal would
    // draw them all as signed.
    if (s_graph && s_sum.n_foreign_in == 0 && !s_sum.share_only)
        wt_bundle_signed_reveal(s_graph, REVEAL_TRAVEL_MS);
    if (s_graph_cap) {
        // "ALL 1 COINS SIGNED" is what the count format says about a one coin
        // spend, and it is wrong in English before it is wrong anywhere else.
        // A single coin gets the word on its own. The plural form still cannot
        // be right in Russian, Polish or Czech, which need three -- this file
        // has no plural machinery and the rest of it dodges the problem the
        // same way, by parenthesising the count or not printing one.
        static char done_buf[64];
        // A shared send: only this signer's inputs were signed, so "ALL n"
        // would count the other signers' too. SIGNED says what happened.
        if (s_sum.n_in == 1 || s_cap_short || s_sum.share_only ||
            s_sum.n_foreign_in > 0) {
            snprintf(done_buf, sizeof done_buf, "%s", sg_word(STR_S_SIGNED_T));
        } else {
            snprintf(done_buf, sizeof done_buf, tr(STR_S_ALL_SIGNED_FMT),
                     (unsigned)s_sum.n_in);
        }
        lv_label_set_text(s_graph_cap, done_buf);
        lv_obj_set_style_text_color(s_graph_cap, wt_accent(), 0);
        lv_obj_add_flag(s_graph_cap, WT_FLAG_ACCENT);
    }
    sign_lbl_say(sg_word(STR_S_SIGNED_T));
    s_signed_len = sw;
    s_finish_tmr = lv_timer_create(finish_sign_cb, REVEAL_MS, NULL);
}

// The card is signing on the worker: wait for it here. The bars and the
// caption already say SIGNING; a catcher over the screen keeps every tap off
// it until the card answers, because the LVGL loop is running meanwhile.
static void card_sign_poll_cb(lv_timer_t *t)
{
    // One snapshot: state, result and length read apart could pair a
    // finished sign with a removal's zero result.
    kiss_ct_state st;
    int rc;
    size_t len;
    kiss_cardtask_result(&st, &rc, &len);
    if (st == CT_SIGNING)
        return;
    lv_timer_delete(t);
    s_csign_tmr = NULL;
    s_card_signing = false;
    if (st == CT_SIGNED && rc == 0 && len > 0) {
        sign_succeeded(len);
        return;
    }
    // -9 is the card or the reader going away (kiss_psbt.c); the rest is a
    // signature the card or this signer refused, said the ordinary way.
    fail_screen(tr(st == CT_SIGNED && rc != -9 ? STR_S_FAIL_SIGN : STR_CD_SIGN_GONE));
}

static void do_sign_cb(lv_timer_t *t)
{
    lv_timer_delete(t);
    s_dosign_tmr = NULL;
    // From here until the result or failure screen replaces this one, the
    // review takes no taps: a tap on an amount during the reveal rebuilt the
    // review with a live BACK, and BACK wiped the signed result before it
    // went out. The exit screens delete s_scr, and the catcher with it.
    lv_obj_t *catcher = lv_obj_create(s_scr);
    lv_obj_remove_style_all(catcher);
    lv_obj_set_size(catcher, LV_PCT(100), LV_PCT(100));
    lv_obj_add_flag(catcher, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_move_foreground(catcher);
    if (kiss_session_card()) {
        s_card_signing = true;
        // Refused means nothing was asked of the card: no answer to wait
        // for, and an earlier CT_SIGNED must not read as this one.
        if (!kiss_cardtask_sign(s_out, sizeof s_out)) {
            s_card_signing = false;
            fail_screen(tr(STR_CD_SIGN_GONE));
            return;
        }
        s_csign_tmr = lv_timer_create(card_sign_poll_cb, 100, NULL);
        return;
    }
    size_t sw = 0;
    // A share only pass goes out through the same exit with this signer's
    // shares in it and no signature: kiss_psbt_sign refuses that pass.
    if ((s_sum.share_only ? kiss_psbt_share(s_out, sizeof s_out, &sw)
                          : kiss_psbt_sign(s_out, sizeof s_out, &sw)) != 0) {
        // Nothing on the graph moved: no strand ever wore the accent, because
        // no signature was ever made.
        fail_screen(tr(STR_S_FAIL_SIGN));
        return;
    }
    sign_succeeded(sw);
}

// The output side settles the moment the owner commits, which is the press and
// not the completion: where the money goes was decided on the screen behind
// this one, and holding the button is not a decision about it. So the strands
// stand down and the padlock goes up under the finger, and the coins on the
// left become the subject for as long as the hold lasts.
//
// The caption does NOT move here, and that is the whole of the difference
// between this and the state below. "SIGNING" while the finger is still
// deciding is a screen claiming a signature that does not exist, which is the
// one sentence a signer may never print. The padlock is the honest press time
// mark: destinations settled, nothing signed.
static void lock_opa_exec(void *var, int32_t v)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)v, 0);
}

static void sign_lock_outputs(void)
{
    if (s_graph) wt_bundle_state(s_graph, WT_BUNDLE_HOLDING);
    if (!s_locked && s_scr) {
        // The mark alone. "LOCKED" has no key, and the word it would borrow is
        // SIGNED -- which the caption on the left and the control below already
        // say, so spelling it here would put the same word on one screen three
        // times. A padlock over the output column says the destinations are
        // settled, in the same glyph the RBF cell uses for a transaction that
        // can no longer be replaced, and it needs no translating.
        // On the caption's own line and at its rung, not above it: the output
        // column's first row begins at y=170, and a larger glyph centred on
        // this band reaches into it.
        s_locked = mk_lbl(WT_ICON_LOCK, SX(748), SY(150), wt_font14(), wt_accent());
        lv_obj_add_flag(s_locked, WT_FLAG_ACCENT);
        // It LANDS rather than appearing. A mark that says "the destinations are
        // settled" arriving between two frames is indistinguishable from a mark
        // that was always there, and this one is the only feedback the output
        // half gives for a press that has not finished yet.
        lv_obj_set_style_opa(s_locked, LV_OPA_TRANSP, 0);
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, s_locked);
        lv_anim_set_values(&a, LV_OPA_TRANSP, LV_OPA_COVER);
        lv_anim_set_duration(&a, 180);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
        lv_anim_set_exec_cb(&a, lock_opa_exec);
        lv_anim_start(&a);
    }
}

// Everything the drag moved, put back. The kit owns the knob and the fill and
// runs both home itself; what belongs to this screen is the GRAPH -- the
// strands it drew forward on the same fraction, the lock overlay and the
// caption that named the state.
//
// Reached from the move hook at zero travel, so an abandoned slide and one
// paused past its window both land here without either being timed.
static void hold_abandon(void)
{
    if (s_graph) {
        wt_bundle_hold(s_graph, 0);
        wt_bundle_state(s_graph, WT_BUNDLE_LIVE);
    }
    if (s_locked) { lv_obj_delete(s_locked); s_locked = NULL; }
    if (s_graph_cap && s_graph_cap_rest[0])
        lv_label_set_text(s_graph_cap, s_graph_cap_rest);
}

// The kit tells this how far the finger has come, 0..255, on every move --
// forward under the drag, backward on the run home, and all the way to 255 on
// the snap. The graph reads the same number the fill does: there is only one
// thing being measured, and it is how far this finger has travelled.
// What is left of the arming seam, in ms. Zero once the acknowledging press
// has had its SIGN_ARM_MS, and zero when there was never one.
static uint32_t sign_arm_left(void)
{
    if (!s_ack_t0) return 0;
    const uint32_t el = lv_tick_elaps(s_ack_t0);
    return el < SIGN_ARM_MS ? SIGN_ARM_MS - el : 0;
}

static void sign_lock_outputs(void);
static void slide_complete(void);
static void sign_slide_done(void *ud) { (void)ud; slide_complete(); }
static void sign_slide_move(int per255, void *ud)
{
    (void)ud;
    if (s_graph) wt_bundle_hold(s_graph, (uint8_t)per255);
    // Zero is the gesture at rest, whichever way it got there.
    if (per255 == 0) hold_abandon();
    else             sign_lock_outputs();
}

static void slide_complete(void)
{
    // The spent bar re-arms on a new press, and with the card signing on its
    // own task the screen is live meanwhile: a second slide must not sign
    // twice. Nor during the 30 ms before signing or the reveal after it: a
    // second completion there would sign again and start a second delivery
    // timer that SIGN's close could no longer reach.
    if (s_card_signing || s_dosign_tmr || s_finish_tmr)
        return;
    // The fill stays where the gesture left it: full, with the lock in the
    // knob. It used to be crossfaded away over 240ms, because the
    // bench's complaint about the old 1200ms hold was that the reward for
    // holding was the bar disappearing -- and the answer to that is now the
    // LOCK, which arrives on the thing the finger moved and stays there.
    if (s_sign_lbl) {
        sign_lbl_say(sg_word(STR_S_SIGNING));
        // The arrow promised travel and the travel is spent: SIGNING is a
        // state, not a direction, so the word stands alone.
        lv_obj_t *par = lv_obj_get_parent(s_sign_lbl);
        lv_obj_t *arr = par ? lv_obj_get_child(par, 1) : NULL;
        if (arr) lv_obj_add_flag(arr, LV_OBJ_FLAG_HIDDEN);
    }
    // Now the caption may say it. The strands are landed, the button is
    // spent, and the next thing that happens on this thread is the call.
    // The accent they are wearing is the commitment; the amounts beside
    // them stay muted until there is a signature over them.
    //
    // The inputs come up to full strength underneath that accent, which is
    // the difference between HOLDING and SIGNING and is invisible while the
    // overlay covers them. It is what the strand falls back to if the
    // signature fails: WT_INK, a coin that was committed, not an accent
    // claiming one that was signed.
    sign_lock_outputs();
    if (s_graph) wt_bundle_state(s_graph, WT_BUNDLE_SIGNING);
    if (s_graph_cap)
        lv_label_set_text(s_graph_cap, sg_word(STR_S_SIGNING));
    // DETAILS and BACK go inert HERE and not on the press -- kiss_psbt_sign
    // blocks the LVGL loop, so a tap landing on either is a tap answered
    // after the signature exists, and a control that looks live while it
    // cannot respond is a control that lies. During the hold nothing
    // blocks, both are answered normally, and standing them down for 1.2s
    // to bring them back would be two controls flickering about nothing.
    for (int i = 0; s_inert[i]; i++) {
        // Arrow actions now: dim every label (the word AND its arrow) and
        // drop the arrow's accent flag so a theme repaint cannot relight a
        // control that stopped answering.
        const uint32_t nc = lv_obj_get_child_count(s_inert[i]);
        for (uint32_t j = 0; j < nc; j++) {
            lv_obj_t *c = lv_obj_get_child(s_inert[i], j);
            lv_obj_set_style_text_color(c, WT_DIM, 0);
            lv_obj_remove_flag(c, WT_FLAG_ACCENT);
        }
        lv_obj_remove_flag(s_inert[i], LV_OBJ_FLAG_CLICKABLE);
    }
    s_dosign_tmr = lv_timer_create(do_sign_cb, 30, NULL);            // let the label paint first
}

static int caution_term(uint16_t bits);
static void caution_term_cb(lv_event_t *e);
static void repaint_verify(void);
// Where BACK goes from the terms page. It is reached two ways -- the [ ? ] on
// DETAILS, and a caution's own sentence on VERIFY -- and a page that always
// returns to DETAILS drops an owner who came from the graph somewhere they
// were not.
static bool s_terms_from_verify;
// The DETAILS deck's explainer cards, declared here because the verify screen
// opens one of them too: the locktime badge on the title line is the same fact
// as the deck's locktime row, so it opens the same card rather than a second
// wording of it.
enum { DT_FEE = 0, DT_LOCKTIME, DT_SIGHASH, DT_RBF, DT_TXID };
static void det_term_cb(lv_event_t *e);
static void details_cb(lv_event_t *e);
static void details_open_cb(lv_event_t *e);   // fresh entry: lands on INPUTS
static void verify_screen(lv_obj_t *parent);

// The full "why". Four reasons can fire at once, and stacked as prose they
// arrived as one grey block that had to be read start to finish to find the one
// that applied. Every reason is already written `TERM: definition` in all 21
// locales, which is exactly what WT_GRID_ICONS eats, so each one becomes a
// badge and a heading and the reader finds theirs by its mark.
//
// The icons are built in the same order as the lines, because the grid pairs
// them by index: a reason that does not fire must take neither slot.
//
// The footer is the thing to DO about all of this, so it belongs to the card
// rather than to any one reason. It rides in the subtitle, where it reads once
// under the title instead of pretending to be an entry with no mark.

// How many reasons can be on screen at once: fee + dust in + merge + gap + one
// of the two change rows, which are mutually exclusive. It is a count of
// REASONS, not a piece of layout, which is why it lives here beside them rather
// than with the SG_ geometry -- and why this card can size its icon array off
// it. The rows page is measured against the same number.
#define SG_ROW_MAX 5

#if KISS_NARROW
// ---- the 3.5in deals the reasons onto more than one card -------------------
// Five cautions do not fit one card on 480x320: each is two lines at the
// smallest body size, and five of them plus the title and trail ran 12 px past
// the floor. So when the entries measure taller than the grid's room, they are
// dealt, in order, onto as few cards as hold them, each titled with its place
// ("1/2"). The cards are stacked with the first on top and the rest hidden;
// closing one uncovers the next, so OK walks through them and the last OK
// returns to the screen. Every card belongs to the screen, so a teardown takes
// the whole stack with it.
static lv_obj_t *s_why_pg[SG_ROW_MAX];

static void why_pg_gone_cb(lv_event_t *e)
{
    const int i = (int)(intptr_t)lv_event_get_user_data(e);
    s_why_pg[i] = NULL;
    // The card under this one, if it is still alive. A screen teardown deletes
    // the stack bottom first, so by the time the top card goes, the ones under
    // it have already cleared their slots and nothing is uncovered.
    if (i + 1 < SG_ROW_MAX && s_why_pg[i + 1])
        lv_obj_remove_flag(s_why_pg[i + 1], LV_OBJ_FLAG_HIDDEN);
}

// Height of one `TERM: definition` entry as the grid lays it out: the run at
// the body size across the text lane beside the badge, never shorter than the
// badge (kiss_theme.c: EXP_FULL_W - GRID_BADGE - GRID_GUT, GRID_BADGE).
static int why_entry_h(const char *line, size_t len)
{
    char buf[512], head[64], run[600];
    snprintf(buf, sizeof buf, "%.*s", (int)len, line);
    const char *def = wt_split_colon(buf, head, sizeof head);
    snprintf(run, sizeof run, "%s %s", head, def ? def : "");
    lv_point_t sz;
    lv_text_get_size(&sz, run, wt_font23(), 0, 0, SX(704) - SX(34) - SX(12),
                     LV_TEXT_FLAG_NONE);
    return sz.y > SX(34) ? sz.y : SX(34);
}

// Opens the reasons as pages when one card cannot hold them. Returns false,
// having opened nothing, when they fit on one card.
static bool why_paged(const char *body, const char *const *icons, int ni,
                      const wt_explain_t *tmpl)
{
    const char *ln[SG_ROW_MAX];
    size_t len[SG_ROW_MAX];
    int h[SG_ROW_MAX], n = 0;
    for (const char *p = body; p && *p && n < SG_ROW_MAX && n < ni; n++) {
        const char *nl = strchr(p, '\n');
        ln[n] = p;
        len[n] = nl ? (size_t)(nl - p) : strlen(p);
        h[n] = why_entry_h(p, len[n]);
        p = nl ? nl + 1 : NULL;
    }
    // The grid's room: under the trail to the floor, less the 4 px it keeps,
    // with the smallest 4 px gap between entries.
    const int room = WT_CONTENT_BOTTOM - (WT_CHROME_STRIP_Y + WT_BR_H) - 4;
    int total = 0;
    for (int i = 0; i < n; i++) total += h[i] + (i ? 4 : 0);
    if (n < 2 || total <= room) return false;

    // As few pages as hold them, then as even as those pages allow, so five
    // reasons read three and two rather than four and one.
    int start[SG_ROW_MAX + 1], np = 0;
    for (int per = (n + 1) / 2; per >= 1 && !np; per--) {
        int k = 0, pages = 0;
        bool ok = true;
        while (k < n && ok) {
            int used = 0, c = 0;
            start[pages++] = k;
            while (k < n && c < per && used + h[k] + (c ? 4 : 0) <= room)
                { used += h[k] + (c ? 4 : 0); k++; c++; }
            if (!c) ok = false;       // one entry taller than the room: no deal
        }
        if (ok) np = pages;
    }
    if (np < 2) return false;
    start[np] = n;

    static char pbody[1792], ptitle[128];
    // Last page first, so the first page is built on top of the stack.
    for (int pg = np - 1; pg >= 0; pg--) {
        size_t o = 0;
        pbody[0] = 0;
        for (int i = start[pg]; i < start[pg + 1]; i++) {
            int w = snprintf(pbody + o, sizeof pbody - o, "%s%.*s",
                             o ? "\n" : "", (int)len[i], ln[i]);
            if (w > 0) { o += (size_t)w; if (o >= sizeof pbody) o = sizeof pbody - 1; }
        }
        char cnt[16];
        snprintf(cnt, sizeof cnt, tr(STR_N_PARTS_FMT), pg + 1, np);
        snprintf(ptitle, sizeof ptitle, "%s  %s", tmpl->title, cnt);
        wt_explain_t x = *tmpl;
        x.title = ptitle;
        x.body = pbody;
        x.icons = icons + start[pg];
        x.icons_count = (size_t)(start[pg + 1] - start[pg]);
        lv_obj_t *card = wt_explain_open(s_scr, &x);
        if (!card) continue;
        s_why_pg[pg] = card;
        if (pg) lv_obj_add_flag(card, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_event_cb(card, why_pg_gone_cb, LV_EVENT_DELETE,
                            (void *)(intptr_t)pg);
    }
    return true;
}
#endif

static void caution_help_cb(lv_event_t *e)
{
    (void)e;
    // sized for the longest translations (Cyrillic/CJK run 2-3 bytes per char);
    // every append clamps o because snprintf returns the WOULD-BE length.
    // Static rather than on the stack: it is 1792 bytes of the main task's
    // 20KB in a callback that can run under a deep LVGL event chain, and the
    // card is opened from one task, one tap at a time. Nothing sensitive
    // outlives the call -- the merge line carries a COUNT of addresses, not
    // an address, and every other line is a fixed translated sentence.
    static char body[1792];
    size_t o = 0;
    const char *icons[SG_ROW_MAX];   // one per reason this card can explain
    int ni = 0;
    uint16_t f = s_sum.caution_flags;
    #define BODY_ADD(icon_, ...) do { \
        if (ni >= SG_ROW_MAX) break;     /* the rows page shows no more */ \
        if (o + 1 < sizeof body) { \
            int w_ = snprintf(body + o, sizeof body - o, __VA_ARGS__); \
            if (w_ > 0) { o += (size_t)w_; if (o >= sizeof body) o = sizeof body - 1; } \
        } \
        icons[ni++] = (icon_); \
    } while (0)
    // Unverified input amounts lead, as their row does: the fee line under
    // it is the number this one puts in doubt. See kiss_psbt.c.
    if (f & WPSBT_C_UNVERIFIED_AMT)
        BODY_ADD(LV_SYMBOL_WARNING, "%s%s", o ? "\n" : "",
                 tr(STR_S_WHY_UNVERIFIED));
    // A send to self has no "what you send" for the fee to be a slice of: the
    // bare percentage on its row is a share of the inputs, and this says so.
    if (f & WPSBT_C_HIGHFEE)
        BODY_ADD(LV_SYMBOL_CUT, "%s%s", o ? "\n" : "",
                 tr(wpsbt_fee_on_inputs(&s_sum) && wpsbt_fee_share_high(&s_sum)
                    ? STR_S_WHY_HIGHFEE_SELF : STR_S_WHY_HIGHFEE));
    if (f & WPSBT_C_SHARED)
        BODY_ADD(LV_SYMBOL_SHUFFLE, "%s%s", o ? "\n" : "",
                 tr(s_sum.share_only ? STR_S_WHY_SHARE_ONLY : STR_S_WHY_SHARED));
    if (f & WPSBT_C_DUST_INPUT)
        BODY_ADD(WT_ICON_DUST, "%s%s", o ? "\n" : "", tr(STR_S_WHY_DUSTIN));
    if (f & WPSBT_C_MERGE_INS) {
        // The number is ADDRESSES, not coins. Coins on one address are already
        // one owner to anyone watching, so counting them named a loss that had
        // already happened and inflated every figure it printed. This is what
        // the transaction actually gives away.
        char m[256];
        snprintf(m, sizeof m, tr(STR_S_WHY_MERGE_FMT),
                 (unsigned)s_sum.n_in_addr);
        BODY_ADD(LV_SYMBOL_LIST, "%s%s", o ? "\n" : "", m);
    }
    // The glossary's DERIVATION PATH mark, because that is what this row is
    // about: not the amount and not the address, the number at the end of the
    // path it was sent to. GLOSS_ICONS[6].
    if (f & WPSBT_C_GAP_CHANGE)
        BODY_ADD(LV_SYMBOL_DIRECTORY, "%s%s", o ? "\n" : "", tr(STR_S_WHY_GAPCH));
    if (f & (WPSBT_C_DUST_CHANGE | WPSBT_C_SMALL_CHANGE))
        BODY_ADD(LV_SYMBOL_MINUS, "%s%s", o ? "\n" : "", tr(STR_S_WHY_TINYCH));
    #undef BODY_ADD
    // No flag set means no grid to draw, and a card with a title and nothing
    // under it is worse than the prose it replaced. The "?" only exists on a
    // flagged row, so this is defensive, not a state a reader reaches.
    if (!o) return;

    wt_explain_t x = {
        .title  = tr(STR_S_WHY_T),
        // NO FOOT. It read "unsure? fix it in your coordinator." under five
        // lines that each stated a fact and stopped, so one sentence carried
        // the what-to-do for all of them and only the reader who got to the
        // bottom of the card saw it. Every line names its own action now --
        // lower it, leave that coin unspent, spend from fewer coins, adjust
        // the amount, rescan -- and a footer repeating them would be the
        // restatement the copy rule cuts.
        .icon   = LV_SYMBOL_WARNING,
        .body   = body,
        .ok_txt = tr(STR_C_OK),
        .sev    = WT_SEV_WARN,
        .mode   = WT_GRID_ICONS,
        .icons  = icons,
        .icons_count = (size_t)ni,
    };
    // ONE reason means the card is ABOUT it, and a single grid line under a
    // title left 250px of nothing -- VOID, and the second of the two screens
    // that check was written for. The claim goes in a value card above the
    // line: the line carries the mechanism and the count, this carries what
    // the payment hands out, which is the thing being asked to be accepted.
    //
    // Merge only, and a second reason here is a second `if` rather than a
    // table -- five claims in an array with four of them NULL reads as a
    // design instead of as the one card that needed it. The others arrive
    // with their own figure already on the screen behind: a fee rate, a
    // change amount, an address index.
    if (ni == 1 && (f & WPSBT_C_MERGE_INS)) {
        x.cap = tr(STR_S_WHY_MERGE_CAP);
        x.val = tr(STR_S_WHY_MERGE_VAL);
    }
#if KISS_NARROW
    if (why_paged(body, icons, ni, &x)) return;
#endif
    wt_explain_open(s_scr, &x);
}

// Tapping the total switches the unit every amount is drawn in. A full
// repaint, like every other state change on this screen: the strand labels,
// the lists and the pair of totals all read the preference, and a partial
// redraw here would be the one path that has to stay in step with
// verify_screen by hand.
static void repaint_verify(void);
static void denom_flip(void)
{
    kiss_settings_set_denom(wt_denom() == WT_DENOM_BTC ? WT_DENOM_SATS
                                                       : WT_DENOM_BTC);
}

// The verify screen redraws whole; the details page rebuilds itself. Both
// register what a tap on any of their figures costs them, so the binding on
// the label stays a plain "this is an amount" and nothing more.
static void denom_tap_verify(void) { denom_flip(); repaint_verify(); }
static void denom_tap_details(void)
{
    denom_flip();
    details_cb(NULL);          // this page rebuilds itself from s_parent
}


// ---- "?" beside the address: the address, big, and what to do with it ----
//
// The card carries the destination ITSELF as its aside, blocked in fours with
// the compared tail lit, over the two-entry lesson. That is the whole point of
// the chip: reading "compare it with your coordinator" on a card that does not
// show you the thing to compare is an instruction with no object, and it is
// what the owner hit when the "?" here answered RBF instead.
//
// It is also where a long destination gets the room it needs. The verify screen
// gives the address one line of a band it shares with the meta row; a silent
// payment address is 117 characters and a taproot one is 62, and this card has
// the whole 704 lane and as many lines as it wants.
//
// A signer can prove the change output is its own and can prove nothing at all
// about someone else's address, so this is the only screen where a destination
// swapped anywhere upstream still gets caught.
static char s_addr_help[128];          // the destination this card is about
// ...and whether these keys have paid it before, read once when the screen is
// built rather than per draw: kiss_payee_seen hashes under the session key, and
// the answer cannot change while one screen is up.
static bool s_addr_known;

static int aside_addr(lv_obj_t *par, int x, int y, int w)
{
    if (!s_addr_help[0]) return 0;
    char grouped[200];                 // 117 + 29 spaces, the worst case
    wt_group4(s_addr_help, grouped, sizeof grouped);
    // mono23 with the tail in the accent, blocked: 42 characters measure 915px
    // grouped, so a bech32 takes two lines of this 704 lane and the silent
    // payment form takes four. Lines are what this card has spare, which is
    // exactly why the address is here and not down there.
    lv_obj_t *ad = wt_addr_spans(par, grouped, w, wt_font_mono23());
    lv_obj_set_pos(ad, x, y);
    lv_obj_update_layout(ad);
    // The caption goes UNDER it, naming the run that is lit rather than the
    // block as a whole -- S_CMP_8 already ships in 21 locales and already says
    // it on the receive screen, so the two screens teach one habit.
    // font23, the rung this exact string already takes on the receive screen
    // and in the sign screen's own address box. It was font14 here alone --
    // an INSTRUCTION about how to check an address, set at the size this
    // device keeps for marks, on the screen where the check happens.
    lv_obj_t *cap = wt_lbl(par, tr(STR_S_CMP_8), x, y + lv_obj_get_height(ad) + SY(6),
                           wt_font23(), MUT_COL);
    (void)cap;
    return lv_obj_get_height(ad) + 6 + lv_font_get_line_height(wt_font23());
}

static void addr_help_cb(lv_event_t *e)
{
    (void)e;
    // Two entries always, three when the mark is on the screen. The third is
    // the ONLY place the repeat mark is explained, which is why it is built
    // here rather than given a "?" of its own: the mark answers a question
    // about this destination, and this is the destination's card.
    static const char *const ICONS[]  = { LV_SYMBOL_EYE_OPEN, LV_SYMBOL_WARNING };
    static const char *const ICONS3[] = { LV_SYMBOL_EYE_OPEN, LV_SYMBOL_WARNING,
                                          LV_SYMBOL_REFRESH };
    static char body[512];
    snprintf(body, sizeof body, "%s%s%s", tr(STR_S_ADDR_HELP_B),
             s_addr_known ? "\n" : "",
             s_addr_known ? tr(STR_S_PAYEE_HELP) : "");
    wt_explain_t x = {
        .title  = tr(STR_R_VT),          // VERIFY ADDRESS, the receive screen's word
        .icon   = LV_SYMBOL_EYE_OPEN,
        .body   = body,
        .ok_txt = tr(STR_C_OK),
        .sev    = WT_SEV_PLAIN,
        .mode   = WT_GRID_ICONS,
        .icons  = s_addr_known ? ICONS3 : ICONS,
        .icons_count = s_addr_known
                     ? sizeof ICONS3 / sizeof ICONS3[0]
                     : sizeof ICONS / sizeof ICONS[0],
        .aside  = s_addr_help[0] ? aside_addr : NULL,
    };
    wt_explain_open(s_scr, &x);
}

// Opening the same card from the address block itself, so the destination is
// its own control and not a label parked under a chip.
static void addr_tap_cb(lv_event_t *e)
{
    const char *a = lv_event_get_user_data(e);
    if (a) {
        snprintf(s_addr_help, sizeof s_addr_help, "%s", a);
        s_addr_known = kiss_payee_seen(a);   // a row's own answer, not the card's
    }
    addr_help_cb(NULL);
}


// The verify screen has no partial redraw: every state change rebuilds it. The
// rebuild has to drop the screen-scoped state first, because the hold timer
// ticks against s_sweep and the graph, and those and s_sign_lbl are about to
// point at objects on the outgoing screen. Both call sites need this and used to
// spell it out; the one that forgot a line is what shipped the orphan.
static void repaint_verify(void)
{
    lv_obj_delete_async(s_scr); s_scr = NULL; s_sign_lbl = NULL;
    s_graph = NULL; s_graph_cap = NULL; s_locked = NULL;
    s_inert[0] = NULL; s_page_lbl = NULL;
    verify_screen(s_parent);
}

// The recipient list reached its end. Once only: scroll events arrive on every
// frame of the drag, and the repaint that lights HOLD TO SIGN rebuilds the very
// object this is attached to.
static void recip_page_seen(void)
{
    if (s_recip_seen) return;
    s_recip_seen = true;
    repaint_verify();
}

// The stroke that turns the output page. The slider on the same glass takes
// horizontal strokes too and keeps them: slide_rule_build removes
// GESTURE_BUBBLE from its own box for exactly this reason, so a drag that
// starts on the slider never reaches here.
static void verify_gesture_cb(lv_event_t *e)
{
    const int step = wt_swipe_step(e);
    if (!step || !s_graph) return;
    const int pages = wt_bundle_pages(s_graph);
    if (pages <= 1) return;
    int to = wt_bundle_page(s_graph) + step;
    if (to < 0 || to >= pages) return;      // the deck ends at both ends
    s_out_page = (uint8_t)to;
    wt_bundle_page_set(s_graph, to);
    // The COUNTER updates in place; the screen is NOT rebuilt for a page turn.
    // Rebuilding it deletes the object the gesture is still being delivered to,
    // and the walk hung on the first stroke that did. Only the gate rebuilds,
    // and only once, because arming the slider is a change to the screen.
    if (s_page_lbl) {
        char pc[16];
        snprintf(pc, sizeof pc, tr(STR_N_PARTS_FMT), to + 1, pages);
        lv_label_set_text(s_page_lbl, pc);
    }
    if (to == pages - 1) recip_page_seen();
}


// ---- verify screen (the heart of the safety model) ----
// Panel geometry, from design/sign-screens-buildable.html option 1b. Every one
// of these was drawn at true 800x480 and measured there rather than guessed.
#define SG_PANEL_Y   SY(150)
#define SG_PANEL_H   SY(120)
#define SG_RECIP_X    SX(24)
#define SG_RECIP_W   SX(468)
#define SG_CHANGE_X  SX(506)
#define SG_CHANGE_W  SX(270)
#define SG_PAD        SX(15)
#define SG_FOOT_RULE SY(288)
#define SG_FOOT_Y    SY(300)
#define SG_ROW_H      SY(56)   // a caution row, on the page the rows now live on
// SG_ROW_MAX is not geometry and is defined with the reasons it counts, above
// caution_help_cb, which needs it before this block is reached.

// The caution bar: one row, always, however many reasons there are. 44 is the
// ack control (40) plus 2px above and below, the least that still reads as a bar.
//
// Everything below it moves down, and the 52px has to come from somewhere. It
// does NOT come from the recipient panel's existence -- that was the defect --
// it comes from 16px of the panel's height and 24px of footer air:
//
//   bar     150..194
//   panels  202..306   (SG_PAN_H_C, 16 shorter; the "compare these 8" hint is
//                       what gives way, and only the hint -- the address and
//                       the two compared runs are both still drawn)
//   rule    314
//   footer  322..379   worst measured case, a network name wrapping to two
//                      lines at font14. WT_CONTENT_BOTTOM is 398.
//
// Measured by overlapcheck across 21 locales, not budgeted on paper: the first
// attempt put the strip 12px past the bottom in pt-BR, ru and tr, and the run
// said so before any of this shipped.
#define SG_BAR_Y     SY(150)
// The 3.5in moves the graph and the bar under it 8 px down. Scaled, the output
// column's top sat on the OUTPUTS caption line: a two line row (the note a
// transaction with no change carries) rose 3 px into the caption. The band
// below had the room -- the bar now ends at 238, 8 clear of WT_SLIDE_BOTTOM.
#define SG_GRAPH_DY  (KISS_NARROW ? 8 : 0)
// 290, not 344: the slide grew the action band to WT_ACTION_Y_SLIDE and the
// bar has to finish above it. 290 + 44 is 334, two clear of WT_SLIDE_BOTTOM.
#define SG_BAR_Y_G   (SY(290) + SG_GRAPH_DY)   // ... and where it sits under the bundle graph
// 56, up from 44, and the number is the ack control's target rather than the
// sentence's height. The bar carries I UNDERSTAND, whose own object is 40 tall
// with 8px of slop -- but a child's slop is gated by the parent it sits in, so
// the target was the BAR's 44px, about 3.3mm on this panel. That is the same
// too-small-for-a-finger the receipt's address had at 40, reported from the
// bench in the same words: it would not open under a finger and opened every
// time under a simulated tap, which lands dead centre.
//
// The band has the room. The graph owns 172..282 and the bar starts at 290, so
// 56 ends it at 346 with WT_CONTENT_BOTTOM at 398 -- 52px still clear for the
// action row. Nothing else keys off this height.
#define SG_BAR_H      SY(56)
// The graph's box. 118 tall on a clean screen; 110 when the caution bar is
// under it, which is the 8px the bar's band needs back.
// The caption line's right edge, and the lane held for the page counter beside
// it. 738 is 10 clear of the LOCK that marks a signed graph at 748; 57 is the
// widest counter ("9/9" at mono23) plus its gap, reserved whether or not one is
// drawn so OUTPUTS does not move when a transaction gains a page.
// Scaled with the canvas: the counter is set a rung or two up on the larger
// boards, and at a bare 57 the 5in's "1/3" began inside the word OUTPUTS.
#define SG_CAP_R     SX(738)
#define SG_CAP_CNT   SX(57)
// The 3.5in sizes that lane off the counter itself. 57 unscaled was the wide
// face's "9/9"; here the counter is 25 px, and the spare 20 pushed OUTPUTS
// onto the input total until the two read as one figure. The counter ends 10
// clear of the lock at SX(748), which SX(738) left at 6.
#define SG_CNT_R     (SX(748) - 10)
#define SG_GRAPH_Y   (SY(172) + SG_GRAPH_DY)
#define SG_GRAPH_H   SY(118)
#define SG_GRAPH_H_C SY(110)
// Several recipients: no address card below, so the graph takes every pixel
// down to the band. 164 and not the old 194 -- the band moved up to 344 to
// hold a knob a thumb can find, and this is the screen that paid most for it.
#define SG_GRAPH_H_MANY SY(164)
#define SG_PAN_Y_C   SY(202)   // panels, with a bar above them
#define SG_PAN_H_C   SY(104)
#define SG_RULE_Y_C  SY(314)
#define SG_FOOT_Y_C  SY(322)
#define SG_FOOT_H     SY(70)   // column rule height, clean screen
#define SG_FOOT_H_C   SY(46)   // ... and with a bar above, where the strip sits lower

// The action row spans the same lane as everything above it: 24..776.
//
// It did not, and that is what the redraw looked wrong from across the room for.
// Every panel on this screen ends at 776 (SG_CHANGE_X + SG_CHANGE_W), the caution
// rows are 24 + 752, and the footer cells sit inside the same lane, but BACK was
// drawn at the app wide WT_BACK_X and stopped at 750. A 26px step, in the one
// place the eye is already tracking a hard vertical edge down the page.
//
// WT_BACK_X is NOT changed to fix this, and the distinction matters. The app has
// no single content lane: Settings' right column ends at 770 and Receive's at
// about 751, both measured off the frames, so moving the shared constant to 776
// would leave BACK hanging past the content on those screens instead. 610 is very
// nearly right for a 48px page margin, which is what kiss_theme.c:373 declares
// and what every screen except this one is drawn to. This screen is the exception,
// so this screen carries the exception.
//
// HANDOFF-01 lists WT_BACK_X 610 under "fixed action geometry" while its own
// coordinate table puts the panels at 24..776. Both cannot hold. The lane won,
// because the lane is the thing the owner can see. That needs amending in
// HANDOFF-01 constraint 3 and in design/README.md rule 3.
// Re-measured off redraw 01, which reverses the order this file used to build:
// BACK at 48, DETAILS at 160, and HOLD TO SIGN in the FAR RIGHT of the lane.
//
// The way out sits leftmost where a thumb rests and can be found without
// looking, and the right corner is reserved for the action that does the
// screen's work. Redraws 01, 02 and 03 all agree on that, so Receive follows the
// same rule. The old arrangement put DETAILS leftmost and BACK in the corner,
// which gave the escape hatch the most valuable target on a screen whose one
// irreversible action was in the middle.
//
// The safety property that mattered is unchanged and is the reason HOLD keeps
// hard coordinates: it never moves, never changes width and never changes label
// between the normal and caution screens, so a tap learned on one lands on the
// same control on the other.

// A caution row carries its own acknowledgement now, so the answer to "I read
// it" lives next to the thing being read instead of in the action row. That is
// what frees HOLD TO SIGN to keep its coordinates in both states, which is the
// entire safety argument of the redraw: the old layout put I UNDERSTAND at
// 238..490 and the sign pill at 310..582, so two taps in the same place could
// become a signature nobody read. SIGN_ARM_MS still guards the seam.
static uint16_t caution_rows(uint16_t f, const char **parts, uint16_t *bits, int cap)
{
    int n = 0;
    // Unverified input amounts lead, above the fee, because they are the one
    // reason that puts the fee row's own number in doubt. First also means the
    // row cap can never drop it, so the gate always asks for it.
    if (n < cap && (f & WPSBT_C_UNVERIFIED_AMT))
        { bits[n] = WPSBT_C_UNVERIFIED_AMT; parts[n++] = tr(STR_S_C_UNPROVEN); }
    // The claim, and the NUMBER that made it a claim. "high fee" on its own
    // asks the reader to take the device's word for it, and the figure it was
    // judged on was a tab away on DETAILS -- so the one screen that flags the
    // fee was the one screen that would not say how big it is.
    //
    // WHICH number, because kiss_psbt.c raises this on either of two tests: a
    // fee that is a tenth or more of the payment, or an outsized sat/vB
    // regardless. Printing the share when the RATE fired would put a small
    // percentage next to the word "high" and read as a contradiction, so each
    // test states its own evidence. Integer percent: this only fires at 10 and
    // above, and a tenth of a percent changes nobody's decision.
    //
    // The bare percentage. It read "26% of the send", then "26% of what you
    // send" before that, and the phrase was most of the line: the bar carries
    // the leading caution plus "+N" for the rest inside 475px, and the longest
    // form pushed it past what font23 holds. Beside the words HIGH FEE a
    // percentage has only one thing it can be a share of, which is what makes
    // this different from the "0% of inputs" other signers print next to no
    // claim at all.
    if (n < cap && (f & WPSBT_C_HIGHFEE)) {
        static char hf[96];
        char fig[48];
        if (wpsbt_fee_share_high(&s_sum))
            snprintf(fig, sizeof fig, tr(STR_S_C_HIGHFEE_PCT),
                     (unsigned long long)(s_sum.fee_sats * 100 / wpsbt_fee_base(&s_sum)));
        else
            snprintf(fig, sizeof fig, tr(STR_S_FEERATE_FMT),
                     (unsigned long long)(s_sum.fee_rate_x10 / 10),
                     (unsigned)(s_sum.fee_rate_x10 % 10));
        // Two spaces, the join tr_sym uses: the claim is translated and the
        // figure is translated, and nothing in between needs to be.
        snprintf(hf, sizeof hf, "%s  %s", tr(STR_S_C_HIGHFEE), fig);
        bits[n] = WPSBT_C_HIGHFEE;       parts[n++] = hf;
    }
    // A shared send says which pass this is, after the fee and before the
    // rest: on a share only pass the row the owner accepts is the statement
    // that nothing is signed in this step.
    if (n < cap && (f & WPSBT_C_SHARED)) {
        bits[n] = WPSBT_C_SHARED;
        parts[n++] = tr(s_sum.share_only ? STR_S_C_SHARE_ONLY : STR_S_C_SHARED);
    }
    if (n < cap && (f & WPSBT_C_DUST_INPUT))
        { bits[n] = WPSBT_C_DUST_INPUT;  parts[n++] = tr(STR_S_C_DUSTIN); }
    // input-side, so it sits with the dust row rather than with the change ones.
    // Five rows is the ceiling this can reach (fee + dust in + merge + gap + one
    // of the two change rows), which is exactly the cap the row stack draws for.
    // A shared send's row makes a sixth possible; then the last row (the
    // change one) is the one not drawn, here and in caution_help_cb alike, so
    // the gate still asks for exactly the rows the owner can see.
    if (n < cap && (f & WPSBT_C_MERGE_INS))
        { bits[n] = WPSBT_C_MERGE_INS;   parts[n++] = tr(STR_S_C_MERGE); }
    // The gap row carries its NUMBER, which none of the others do. "change out
    // of reach" is a claim about a specific address and the index is the whole
    // evidence -- an owner who has genuinely spent a thousand times needs to
    // see it is 1024 and not 99999 to know which of the two this is.
    //
    // Function-static, like the merge line in caution_help_cb: this returns
    // POINTERS and every caller reads them before it calls again -- the rows
    // page builds its whole stack in the loop below, the verify bar takes
    // parts[0] on the next line. One UI task, so there is no second writer.
    if (n < cap && (f & WPSBT_C_GAP_CHANGE)) {
        static char g[64];
        uint32_t idx = 0;
        for (int i = 0; i < (int)s_sum.n_out && i < WPSBT_MAX_OUTS; i++)
            if (s_sum.outs[i].is_change && s_sum.outs[i].index >= s_sum.outs[i].gap_floor)
                { idx = s_sum.outs[i].index; break; }
        snprintf(g, sizeof g, tr(STR_S_C_GAPCH), (unsigned)idx);
        bits[n] = WPSBT_C_GAP_CHANGE;    parts[n++] = g;
    }
    // DECIDED: the two change rows are exclusive and the dust one wins, even
    // though kiss_psbt.c raises them PER OUTPUT and can therefore set both --
    // one change output under the dust floor and a second between the floor
    // and 5000. Both bits set draws the dust row only, and caution_all_bits
    // reads back through here, so the gate asks for the rows the owner can
    // see and stays consistent.
    //
    // Splitting them was considered and dropped. It takes the stack to six on
    // a page built for five (SG_ROW_MAX, and the ceiling argument above), and
    // it buys a second row saying "tiny change" beside a row already saying
    // "dust change" -- the same sentence about the same fault, for a two
    // change output transaction almost no coordinator builds. What is lost is
    // real and it is one line of a soft privacy caution, not a claim about
    // where the money goes.
    if (n < cap && (f & WPSBT_C_DUST_CHANGE))
        { bits[n] = WPSBT_C_DUST_CHANGE; parts[n++] = tr(STR_S_C_DUSTCH); }
    else if (n < cap && (f & WPSBT_C_SMALL_CHANGE))
        { bits[n] = WPSBT_C_SMALL_CHANGE; parts[n++] = tr(STR_S_C_SMALLCH); }
    return (uint16_t)n;
}

static uint16_t caution_all_bits(uint16_t f)
{
    const char *p[SG_ROW_MAX]; uint16_t b[SG_ROW_MAX];
    uint16_t n = caution_rows(f, p, b, SG_ROW_MAX), all = 0;
    for (int i = 0; i < n; i++) all |= b[i];
    return all;
}

// The row stack lives on its own screen now (cautions_screen), so acking has two
// possible things to redraw. See the note above verify_screen's caution bar for
// why the rows left the verify screen.
static bool s_on_cautions;
static void cautions_screen(void);
static void repaint_cautions(void)
{
    lv_obj_delete_async(s_scr); s_scr = NULL; s_sign_lbl = NULL;
    s_graph = NULL; s_graph_cap = NULL; s_locked = NULL;
    s_inert[0] = NULL; s_page_lbl = NULL;
    cautions_screen();
}

static void ack_bit(uint16_t bit)
{
    s_ack_flags |= bit;
    s_ack_t0 = lv_tick_get();               // arm the seam, same as the old gate
    if ((s_ack_flags & caution_all_bits(s_sum.caution_flags))
        == caution_all_bits(s_sum.caution_flags))
        s_ack = true;
    if (s_on_cautions) repaint_cautions();  // this row goes green, and
    else               repaint_verify();    // HOLD TO SIGN lights when all are in
}

static void unverified_ack_ok(void) { ack_bit(WPSBT_C_UNVERIFIED_AMT); }

static void row_ack_cb(lv_event_t *e)
{
    uint16_t bit = (uint16_t)(uintptr_t)lv_event_get_user_data(e);
    // The unverified-amounts row is the one acceptance whose consequence is
    // not on the screen behind it: the fee shown may not be the fee paid. So
    // its I UNDERSTAND opens that sentence, and only the card's own I
    // UNDERSTAND accepts it. A tap anywhere else closes the card and leaves
    // the row open, so the slide cannot arm without the sentence on glass.
    if ((bit & WPSBT_C_UNVERIFIED_AMT) && !(s_ack_flags & WPSBT_C_UNVERIFIED_AMT)) {
        wt_explain_t x = {
            .title  = tr(STR_S_C_UNPROVEN),
            .icon   = LV_SYMBOL_WARNING,
            .body   = tr(STR_S_WHY_UNVERIFIED),
            .ok_txt = tr(STR_C_I_UNDERSTAND),
            .sev    = WT_SEV_WARN,
            .mode   = WT_BODY_PROSE,
            .on_ok  = unverified_ack_ok,
        };
        wt_explain_open(s_scr, &x);
        return;
    }
    ack_bit(bit);
}

static void cautions_open_cb(lv_event_t *e)
{
    (void)e;
    lv_obj_delete_async(s_scr); s_scr = NULL; s_sign_lbl = NULL;
    s_graph = NULL; s_graph_cap = NULL; s_locked = NULL;
    s_inert[0] = NULL; s_page_lbl = NULL;
    s_on_cautions = true;
    cautions_screen();
}

static void cautions_back_cb(lv_event_t *e)
{
    (void)e;
    s_on_cautions = false;
    repaint_verify();
}

// sg_panel is gone: the bordered blocks it drew -- caution rows, the caution
// bar, the header badge, the STOP verdict -- all read as boxes on a page the
// bench asked cleared of them. Rows are ruled now, controls are words with
// marks, and the verdict wears the left rule every claim block wears.

static lv_obj_t *sg_lbl(lv_obj_t *par, const char *txt, int x, int y,
                        const lv_font_t *f, lv_color_t col)
{
    lv_obj_t *l = lv_label_create(par);
    lv_label_set_text(l, txt);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, col, 0);
    return l;
}

// A 1px rule. WT_DIV, because it divides content inside one surface rather than
// marking where a surface meets the page (that is WT_HAIR, and it belongs to
// the action bar alone).
static void sg_rule(int x, int y, int w, int h)
{
    lv_obj_t *r = lv_obj_create(s_scr);
    lv_obj_remove_style_all(r);
    lv_obj_set_pos(r, x, y);
    lv_obj_set_size(r, w, h);
    lv_obj_set_style_bg_color(r, WT_DIV, 0);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
}

// The unboxed word action lives in the kit now: wt_word_action, the same
// form the band's arrow actions wear, for controls that live inside a row.

// ---- the caution rows, on a page of their own ------------------------------
// They used to be drawn on the verify screen INSTEAD of the output panels, and
// that is the bug this page exists to close: the address the owner was being
// asked to sign for disappeared the moment the device found anything to warn
// about, which is precisely when it matters most. A coordinator could reach
// that state on purpose -- five inputs, or a dust coin planted last week -- so
// the screen showed least about the transactions it trusted least.
//
// Rows cannot share the verify screen with the panels: four of them at the
// metric that keeps a row readable is 236px, and the band between the hero and
// the footer is 138. One of the two had to move, and it is not going to be the
// address. Here they get the whole page and the comfortable 56px metric back.
static void cautions_screen(void)
{
    const char *parts[SG_ROW_MAX]; uint16_t bits[SG_ROW_MAX];
    uint16_t np = caution_rows(s_sum.caution_flags, parts, bits, SG_ROW_MAX);

    // No subtitle. The file name is on the screen this one was opened from and
    // on the screen it goes back to, and here it would cost row 0 its top edge.
    mk_screen(s_parent, tr(STR_S_WHY_T), NULL);
    wt_help_chip(s_scr, SX(738), SY(34), WARN_COL, caution_help_cb, NULL);

    // 88 + 5*56 + 4*4 = 384, against WT_CONTENT_BOTTOM at 398. The 4px gap
    // rather than the verify screen's 8 is what buys that: it was put here for
    // a fifth row that then did not exist, and the gap-limit reason is it.
    // Four rows is 324 and unchanged, so the common stacks did not move down.
    // RULED rows now, not bordered panels: the same lane the def lists use --
    // mark, sentence, the control at the right, a hairline between rows and
    // nothing drawn around any of it. The bench asked the warning boxes gone
    // with the rest of the page's.
    // The 3.5in starts the stack at 48 and steps it 40, not 58 and 41. Scaled,
    // the fifth row's box and its I UNDERSTAND ran to 259, through the floor
    // and into the moat above BACK; now it ends at 245. 48 is still 8 under
    // the "?" beside the title.
    int y = KISS_NARROW ? 48 : SY(88);
    for (int i = 0; i < np; i++) {
        bool done = (s_ack_flags & bits[i]) != 0;
        lv_obj_t *row = lv_obj_create(s_scr);
        lv_obj_remove_style_all(row);
        lv_obj_set_pos(row, SX(24), y);
        lv_obj_set_size(row, SX(752), SG_ROW_H);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        // WARN_COL raw, NOT through wt_ink_for. The rule that function carries
        // is that a caution's WORDS take the accent and its GLYPH keeps the
        // amber -- so running the glyph through it does the exact opposite,
        // and both of this screen's warning marks did. The header chip two
        // hundred lines up has it right, which is what the pair looked like on
        // glass: an amber triangle beside an accent count in the corner, and an
        // accent triangle beside ink text on the bar under the graph.
        sg_lbl(row, done ? LV_SYMBOL_OK : LV_SYMBOL_WARNING, SG_PAD, SY(14),
               wt_font23(), done ? OK_COL : WARN_COL);
        lv_obj_t *t = lv_label_create(row);
        lv_obj_set_pos(t, SX(52), SY(15));
        lv_obj_set_style_text_color(t, done ? MUT_COL : INK_COL, 0);
        // 30px, not 24. A caution IS a sentence and the house rule puts a
        // sentence at font23 -- and at 24 the tallest rung that fits is
        // font14, so every caution on this device was being read at the size
        // reserved for chip labels and unit suffixes. The row is 56 tall and
        // the text starts at 15, so 30 clears its own box with room; the FIT
        // gate's carve-out for a 24px lane was the box deciding, and the box
        // was wrong.
        wt_note_fit(t, parts[i], SX(491) - SX(16), SY(30));
        wt_tiny_ok(t);

        lv_obj_t *ctl;
        if (done)
            ctl = wt_word_action(row, LV_SYMBOL_OK, NULL, true, OK_COL,
                                 false, NULL, NULL);
        else
            ctl = wt_word_action(row, LV_SYMBOL_OK, tr(STR_C_I_UNDERSTAND),
                                 true, wt_accent(), true, row_ack_cb,
                                 (void *)(uintptr_t)bits[i]);
        // FILL THE BAR'S HEIGHT. wt_word_action sizes itself to 40 for the
        // rows it usually lives on; here the bar is the target's ceiling, so
        // the control takes all of it and the 8px slop it carries stops being
        // clipped away to nothing.
        lv_obj_set_height(ctl, SG_BAR_H);
        lv_obj_align(ctl, LV_ALIGN_RIGHT_MID, -SG_PAD, 0);
#if KISS_NARROW
        // The sentence ends where the control begins, measured: the fixed
        // lane was sized for I UNDERSTAND, and JEG FORSTÅR is wider, so the
        // caution ran under its tick. One still too long for its lane takes
        // the row's two lines rather than the control's pixels.
        lv_obj_update_layout(ctl);
        lv_obj_update_layout(t);
        const int t_lane = lv_obj_get_x(ctl) - SX(12) - SX(52);
        if (lv_obj_get_width(t) > t_lane) {
            lv_obj_set_width(t, t_lane);
            lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
            lv_obj_update_layout(t);
            int ty = (SG_ROW_H - lv_obj_get_height(t)) / 2;
            if (ty < 0) ty = 0;
            lv_obj_set_y(t, ty);
        }
#endif
        if (i) sg_rule(SX(24), y - 2, SX(752), 1);
        y += SG_ROW_H + (KISS_NARROW ? 3 : 4);
    }

    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SG_BACK_X140,
                    WT_ACTION_Y, SX(140), true, cautions_back_cb, NULL);
}


#if KISS_NARROW
// The words SIGNING AS ride in the corner only when no badge wants the row:
// on 480 px the title, a TESTNET or locktime badge and the words plus the
// fingerprint do not fit together, and the key mark beside the fingerprint
// says the same thing. The badge is the fact that must not be dropped.
static bool hdr_words(void)
{
    return !s_sum.testnet && !s_sum.lock_binds && !s_sum.n_rel_lock;
}

// The corner chip's width before it is built, from the same strings and
// faces the chip draws with, so the badge chain can end short of it.
static int hdr_chip_w(uint16_t np)
{
    lv_point_t a, b;
    char buf[32];
    if (np) {
        lv_text_get_size(&a, LV_SYMBOL_WARNING, wt_font23(), 0, 0, LV_COORD_MAX,
                         LV_TEXT_FLAG_NONE);
        snprintf(buf, sizeof buf, "%u", (unsigned)np);
        lv_text_get_size(&b, buf, wt_font_mono23(), 0, 0, LV_COORD_MAX,
                         LV_TEXT_FLAG_NONE);
    } else {
        char kb[64];
        if (hdr_words())
            snprintf(kb, sizeof kb, "%s  %s", WT_ICON_KEY, tr(STR_S_SIGNING_AS));
        else
            snprintf(kb, sizeof kb, "%s", WT_ICON_KEY);
        lv_text_get_size(&a, kb, wt_font14(), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        lv_text_get_size(&b, "00000000", wt_font_mono14(), 0, 0, LV_COORD_MAX,
                         LV_TEXT_FLAG_NONE);
    }
    return a.x + SX(10) + b.x;
}
#endif

// The 3.5in's title line: its badges share one centre with the title and the
// corner chip. Scaled, a 24 px badge hung from y 17 to 41: four pixels below
// the fingerprint beside it and one above the header rule at 42. Centred on 22
// it keeps 5 under the card's top edge and 8 over the rule. Read only on that
// board; the wide one keeps its own y.
#define SG_HDR_CY 22
#define SG_HDR_Y(o) (SG_HDR_CY - lv_obj_get_height(o) / 2)

static void verify_screen(lv_obj_t *parent)
{
    wt_denom_on_tap(denom_tap_verify);   // what a tap on any figure here costs
    char buf[160], a[32], b[32];
    s_parent = parent;                    // details page rebuilds us from here
    mk_screen(parent, tr(STR_S_T), NULL);

    const char *parts[SG_ROW_MAX]; uint16_t bits[SG_ROW_MAX];
    uint16_t np = (s_sum.status == WPSBT_CAUTION)
                    ? caution_rows(s_sum.caution_flags, parts, bits, SG_ROW_MAX) : 0;

    // ---- header ---------------------------------------------------------
    // The filename is not translated and never will be, so it is mono: it is
    // the one string on this row whose exact characters the owner may need to
    // read back against what their coordinator sent.
    // wt_screen puts the title at x=48, font34, letter_space 3. The drawing's
    // x=132 assumed a tighter title than this device actually draws, and in a
    // locale whose word for SIGN is longer than English the collision gets
    // worse. Measured, not assumed.
    //
    // A file that already has a signature beside it on the card says so HERE
    // too, not just on the row that was tapped -- this is the screen that asks
    // for the hold, so it is the screen that has to carry the fact. It does not
    // block anything: re-signing is deterministic and is the right move when a
    // card write failed. It just means the owner always knows which it is.
    //
    // The badge is placed FIRST and right anchored, then the filename is bounded
    // to whatever lane is left, which is the discipline wt_row_x already uses.
    // Sized rather than assumed: this band is shared with the header chip at
    // x=540, and a long filename used to be free to run under it.
    {
        // Measured off the LABEL, not a font guess: the chrome head decides
        // the title's face now, and a measurement against the old font34 put
        // the filename 20px adrift the day the face changed.
        lv_obj_t *tl = wt_screen_title(s_scr);
        lv_obj_update_layout(tl);
#if KISS_NARROW
        // The corner chip takes its content's width on the 3.5in, so the
        // lane the badges chain leftward from starts where THAT chip does,
        // not where the wide chip's fixed 236 px box began -- the testnet
        // badge was drawn over SIGNING AS on the first flash of this layout.
        int fx = SX(48) + (tl ? lv_obj_get_width(tl) : SX(120)) + SX(30),
            fr = SX(776) - hdr_chip_w(np) - 12;
#else
        int fx = SX(48) + (tl ? lv_obj_get_width(tl) : SX(120)) + SX(30), fr = SX(530);
#endif
        if (s_src == SRC_SD && s_cur_signed) {
            // The badge has to say the SAME thing the row said. The list draws
            // the two signed states apart on purpose -- a *-signed.psbt IS the
            // signature (OK), a source that already carries one is a do-not-
            // redo (WARN) -- and this screen ignored the distinction and warned
            // about both. So one transaction signed once showed SIGNATURE in
            // green on one row and SIGNED ALREADY in amber on the other, then
            // said "signed already" on both when either was opened: two names
            // and two colours for one file, and the device appearing to
            // contradict its own list.
            const bool is_out = is_signed_name(s_cur);
            // font14, NOT mono: the mono faces carry no icon plane, so a
            // symbol set in them draws a placeholder box.
            lv_obj_t *w = sg_lbl(s_scr,
                                 is_out ? tr_sym(LV_SYMBOL_OK, STR_S_ROW_SIGNATURE)
                                        : tr_sym(LV_SYMBOL_WARNING, STR_S_SIGNED_ALREADY),
                                 0, SY(33), wt_font14(),
                                 is_out ? OK_COL : wt_ink_for(WARN_COL));
            lv_obj_update_layout(w);
            int ww = lv_obj_get_width(w);
            lv_obj_set_pos(w, fr - ww, KISS_NARROW ? SG_HDR_Y(w) : SY(33));
#if KISS_NARROW
            // This badge is never dropped, so on a line too short for both
            // the TITLE gives way, a rung at a time: ПОДПИСАТЬ and its cursor
            // ran into УЖЕ ПОДПИСАНО. fx is re-measured for the chain after it.
            if (tl && fx > fr - ww) {
                wt_title_fit(s_scr, fr - ww - SX(30) - SX(48));
                lv_obj_update_layout(tl);
                fx = SX(48) + lv_obj_get_width(tl) + SX(30);
            }
#endif
            fr -= ww + 12;
        }
        // THE NETWORK, and only when it is not mainnet. It was half of an
        // ellipsised strip below the graph -- "TESTNET, practice coins  ·
        // REPLACEABL..." -- which is where a fact goes to be unread. Here it is
        // a badge on the title line, beside the amount's own screen furniture
        // rather than buried under the graph, and absent entirely on mainnet so
        // an ordinary spend reads with nothing extra in the header.
        //
        // IN THE fr CHAIN, not floating on top of it. The comment below this
        // block says nothing new may appear on this line and collide with the
        // filename -- and it is right: the filename's box deliberately spans
        // the whole middle band so it can ellipsise, so anything parked over it
        // overlaps by box whatever the frame looks like. Two attempts did
        // exactly that. Reserving the width out of fr first is the mechanism
        // this line already has, and the filename shrinks for it like it does
        // for the signed badge above.
        // DECIDED: the NETWORK badge yields its lane to the LOCKTIME badge,
        // not the other way round. Both are placed out of the same right to
        // left fr chain and both used to end in a bare lv_obj_delete when the
        // line ran out -- and on a long title the one that lost was always the
        // locktime, because it is placed last.
        //
        // That is backwards, and each block's own comment says so. The network
        // drops "because the network is on the DETAILS deck as well, so
        // dropping it here costs the reader a tap, not the fact". The locktime
        // badge EXISTS because its deck row is "where a fact goes to be
        // unread" -- it was added to get that fact off the third tab and onto
        // the glass. So dropping the locktime costs the fact, and dropping the
        // network costs a tap.
        //
        // Measured, not theoretical: on the Dutch and Russian sign screens the
        // title, the network chip and the fingerprint left the locktime badge
        // under its 12px clearance even in the degraded form below, so it took
        // the else branch and an owner signing a time locked payment was never
        // told. The German case in the comment further down is the same bug
        // caught one locale earlier and fixed only as far as German needed.
        //
        // The trade only arises on TESTNET, because that is the only time a
        // network chip is drawn at all, and it fails in the safe direction.
        // A missing network chip is what MAINNET looks like, so an owner who
        // loses it reads the screen as more serious than it is and is more
        // careful, not less. A missing locktime is the opposite: the payment
        // reads as spendable now, and it is not.
        lv_obj_t *net_badge = NULL;
        int net_w = 0;
        if (s_sum.testnet) {
            // The name alone. It read "TESTNET, practice coins", which is a
            // name and a caption crammed onto a chip that has no caption
            // lane -- and the mark beside it already says the coins are not
            // to be trusted. The caption survives where a lane exists for it,
            // which is the Settings row's sub.
            //
            // tr_sym takes a key and this is not one: chain names are proper
            // nouns and kiss_net_name_of returns them untranslated, the same
            // as the home badge and the Settings row. Same two-space join
            // tr_sym uses, so the chip is spaced like every other one.
            char nl[32];
            snprintf(nl, sizeof nl, "%s  %s", LV_SYMBOL_WARNING,
                     kiss_net_name_of(s_sum.net));
            lv_obj_t *nb = wt_state_chip(s_scr, nl, WT_WARN);
            lv_obj_update_layout(nb);
            int nw = lv_obj_get_width(nb);
            // Only if the line can hold it. On a file that already carries a
            // SIGNED ALREADY badge the chain runs out of lane, and a badge
            // placed anyway lands on the TITLE -- which the gate caught on
            // sim_sign_known. The network is on the DETAILS deck as well, so
            // dropping it here costs the reader a tap, not the fact.
            if (fr - nw - 12 - fx >= 60) {
                lv_obj_set_pos(nb, fr - nw, KISS_NARROW ? SG_HDR_Y(nb) : SY(26));
                fr -= nw + 12;
                net_badge = nb;
                net_w = nw;
            } else {
                lv_obj_delete(nb);
            }
        }
        // WHEN it can be sent, when that is not now. A locktime that binds
        // makes an ordinary looking payment unbroadcastable until the block it
        // names, and every figure on this screen is silent about it -- it was
        // one line on the DETAILS deck's third tab, which is where a fact goes
        // to be unread.
        //
        // A BADGE and not a caution, in the same chain and the same slot class
        // as the network: the signer is offline, so it cannot tell a
        // coordinator's ordinary anti-fee-sniping locktime from a lock set
        // months out, and an acknowledgement on every Sparrow transaction is
        // the fatigue this file already refuses to spend on RBF and fee rate.
        // The owner knows roughly where the chain is; the block is the fact
        // they need and this states it.
        //
        // WT_MUT, deliberately not WT_WARN: nothing is wrong, something is
        // scheduled. Amber on this screen is a thing that needs acknowledging.
        // The same badge says so when an input asks its coin for a minimum
        // AGE (BIP68): that too is when, not whether, and the card it opens
        // states both. An absolute lock takes the badge when there are both,
        // and the card names the age beside it.
        if (s_sum.lock_binds || s_sum.n_rel_lock) {
            char ll[64], ra[48], lw_when[24];
            rel_max_str(ra, sizeof ra);
            lock_when_str(lw_when, sizeof lw_when, false);
            snprintf(ll, sizeof ll, "%s  ", WT_ICON_LOCK);
            if (s_sum.lock_binds && wpsbt_lock_is_time(s_sum.locktime))
                snprintf(ll + strlen(ll), sizeof ll - strlen(ll),
                         tr(STR_S_LOCK_DATE_FMT), lw_when);
            else if (s_sum.lock_binds)
                snprintf(ll + strlen(ll), sizeof ll - strlen(ll),
                         tr(STR_S_LOCK_AFTER_FMT), (unsigned)s_sum.locktime);
            else
                snprintf(ll + strlen(ll), sizeof ll - strlen(ll),
                         tr(STR_S_RLOCK_BADGE_FMT), ra);
            lv_obj_t *lb = wt_state_chip(s_scr, ll, WT_MUT);
            // The MARK in the theme's colour, the block number muted, the rim
            // and tint left where wt_state_chip put them. Its own split only
            // fires for WT_WARN, so this is the same recolor the caption above
            // uses, applied over the top.
            {
                char lm[96];
                snprintf(lm, sizeof lm, "%s  #%02X%02X%02X %s#", WT_ICON_LOCK,
                         MUT_COL.red, MUT_COL.green, MUT_COL.blue,
                         ll + strlen(WT_ICON_LOCK) + 2);
                lv_label_set_recolor(lb, true);
                lv_label_set_text(lb, lm);
                lv_obj_set_style_text_color(lb, wt_accent(), 0);
            }
            lv_obj_update_layout(lb);
            int lw = lv_obj_get_width(lb);
            // The same guard the network badge takes -- a badge placed on a
            // line that has run out of lane lands on the TITLE -- with a
            // smaller reserve, because the 60 above is the width the FILENAME
            // needed and this screen no longer draws one. What is left is
            // clearance from the title, and 12 is that. At 60 the badge never
            // appeared at all.
            //
            // The mark is reserved FIRST so it lands to the RIGHT of the badge
            // it explains. This chain fills right to left, so a "?" placed
            // after the badge sits BEFORE it -- which is how it drew, a help
            // mark leading the thing it is about.
            //
            // 30px, and this is the tightest line on the device: the badge read
            // "NOT BEFORE 5127853" and left 22px of lane beside the network
            // chip, which is not 42, so the mark could never draw on testnet --
            // the walk runs there and photographed a badge with no way in. The
            // word came off the badge instead of the mark: the lock and the
            // block number are the FACT, and "not before" is the explanation,
            // which is what the card says. On a line that still runs out -- a
            // locale whose word for SIGN is long -- the mark gives way and the
            // badge stays tappable.
            //
            // The mark's lane is its ring, which is drawn SX(30) wide on the
            // wide canvases. Reserved at a bare 30 the 5in's 48 px ring stood
            // 6 px inside the badge beside it. The 3.5in keeps its 30: its
            // ring is placed and sized by its own rules.
            const int qw = KISS_NARROW ? 30 : SX(30);
            bool q_fits = (fr - qw - 12 - lw - 12 - fx >= 12);
            // ...and when even the badge alone will not fit, the WORD goes
            // and the mark and the number stay. German is the case: "SIGN" is
            // SIGNIEREN, five characters longer, which is about 95px off the
            // front of this line, and the badge missed by under twenty. It was
            // deleted, so a German owner signing a time locked payment was
            // never told -- and the walk asserts the badge, so it FAILED there
            // and stopped, leaving every stop after it unchecked in de, and in
            // any other locale with a long word for SIGN.
            //
            // Same move the comment above records, one step further: the lock
            // and the block number are the fact, "BLOCK" is the label, and the
            // card one tap away is where the word is taught. A number under a
            // lock is not ambiguous on a line that also carries the network
            // and the fingerprint.
            if (!q_fits && fr - lw - 12 - fx < 12) {
                char lnm[96];
                snprintf(lnm, sizeof lnm, "%s  #%02X%02X%02X %s#", WT_ICON_LOCK,
                         MUT_COL.red, MUT_COL.green, MUT_COL.blue,
                         s_sum.lock_binds ? lw_when : ra);
                lv_label_set_text(lb, lnm);
                lv_obj_update_layout(lb);
                lw = lv_obj_get_width(lb);
                q_fits = (fr - qw - 12 - lw - 12 - fx >= 12);
            }
            // LAST, and only once the word has already gone: take the
            // network's lane back. Its chip is the widest thing on this line
            // that is not the title, and it is the one whose own comment
            // volunteers that it can go. Reclaiming it is what stops the
            // else branch below from ever eating the locktime on a locale
            // whose word for SIGN is long -- nl and ru today, and whichever
            // one is long next.
            if (!q_fits && fr - lw - 12 - fx < 12 && net_badge) {
                lv_obj_delete(net_badge);
                net_badge = NULL;
                fr += net_w + 12;
                q_fits = (fr - qw - 12 - lw - 12 - fx >= 12);
            }
            if (q_fits || fr - lw - 12 - fx >= 12) {
                if (q_fits) {
                    wt_help_chip(s_scr, fr - SX(30),
                                 KISS_NARROW ? SG_HDR_CY - SX(30) / 2 : SY(26),
                                 wt_accent(),
                                 det_term_cb, (void *)(uintptr_t)DT_LOCKTIME);
                    fr -= qw + 12;
                }
                lv_obj_set_pos(lb, fr - lw, KISS_NARROW ? SG_HDR_Y(lb) : SY(26));
                fr -= lw + 12;
                // The badge opens the card too, so the pair is one target: a
                // lock and a block number says WHEN and not WHAT, and locktime
                // is the least known word on the strip. It is the SAME card the
                // DETAILS deck's own locktime row opens -- no key, no second
                // wording.
                lv_obj_add_flag(lb, LV_OBJ_FLAG_CLICKABLE);
                lv_obj_set_ext_click_area(lb, 8);
                lv_obj_add_event_cb(lb, det_term_cb, LV_EVENT_CLICKED,
                                    (void *)(uintptr_t)DT_LOCKTIME);
            } else {
                lv_obj_delete(lb);
            }
        }
        // Below about 60px a filename is ellipsis and one character, which tells
        // nobody anything. It is already on the row that was tapped and in the
        // DETAILS page title, so drop it rather than let it collide.
        // DECIDED: the sign review band does NOT name the transaction's file; that line was
        // cut rather than fixed.
        // NO FILENAME HERE, and no "camera" either. Both were cut rather
        // than fixed.
        //
        // The reader tapped that name on the file list one screen back, or
        // watched the camera assemble the transaction, so the line restated
        // what they had just done -- which is the copy rule's own example of a
        // string to cut. And a filename is the COORDINATOR'S bookkeeping, not
        // a fact about the payment: what says this is the right transaction is
        // the amount and the destination, and both are on this screen at full
        // size. A name in the corner never checked anything.
        //
        // What it cost to keep was the whole band. The line ran under the
        // title beside the signed badge, the network chip and the fingerprint,
        // and it was the only unlabelled string among them. It also carried
        // two defects for as long as it existed: set in the smallest face on
        // the device, and, once that was corrected, handing a translated
        // phrase to a filename tail-fold so a scanned transaction read
        // "scan...ansaction" on the screen where a payment is approved.
        //
        // fx survives because the badge and the chip above measure their lane
        // against it: they may not run back under the title.
        (void)fx;
    }

    // The chip at the top right is ONE slot in two states. The caution count
    // replaces the fingerprint at the same x, y, w and h, so nothing new can
    // ever appear here and collide with the title or the filename. That is
    // defect 01 from the review, closed by deletion rather than by relocation.
    //
    // Held, because ONE screen below takes it away: the ownership STOP frames
    // this same fingerprint beside the one the transaction asks for, at a size
    // the two can be compared at, and a font14 copy of the left half in the
    // corner is the value-beside-a-value the copy rule cuts.
    lv_obj_t *hdr_chip = NULL;
    {
        // Bare labels in the corner now, not a bordered badge: the box drew a
        // button where nothing is tappable, and the bench asked the page's
        // boxes gone. Same slot, same two states, right-aligned to the 776
        // lane the exits use.
        lv_obj_t *chip = hdr_chip = lv_obj_create(s_scr);
        lv_obj_remove_style_all(chip);
        lv_obj_set_pos(chip, SX(540), SY(14));
#if KISS_NARROW
        // The box is a number here and the words in it are not three fifths
        // of theirs: it takes its content's width and keeps the right edge.
        lv_obj_set_size(chip, LV_SIZE_CONTENT, SY(36));
        // Everything right of the title (SIGN and its cursor end by 140):
        // the network chip and the fingerprint share this row.
        lv_obj_set_style_max_width(chip, SX(776) - SX(140), 0);
#else
        lv_obj_set_size(chip, SX(236), SY(36));
#endif
        lv_obj_remove_flag(chip, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_flow(chip, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(chip, LV_FLEX_ALIGN_END,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(chip, SX(10), 0);
        if (np) {
            // Two labels, not one. The symbol is a FontAwesome codepoint and
            // the mono faces carry no icon plane, so setting both in mono drew
            // the count next to a placeholder box. That box is the missing
            // fallback doing its job: it makes a wrong font obvious instead of
            // quietly resolving one size smaller.
            lv_obj_t *g = lv_label_create(chip);
            lv_label_set_text(g, LV_SYMBOL_WARNING);
            lv_obj_set_style_text_font(g, wt_font23(), 0);
            lv_obj_set_style_text_color(g, WARN_COL, 0);
            snprintf(buf, sizeof buf, "%u", (unsigned)np);
            lv_obj_t *t = lv_label_create(chip);
            lv_label_set_text(t, buf);
            lv_obj_set_style_text_font(t, wt_font_mono23(), 0);
            lv_obj_set_style_text_color(t, wt_ink_for(WARN_COL), 0);
        } else {
            uint8_t fp[4];
            kiss_ui_last_fp(fp);
            // The key is step 2's mark on the HOW SIGNING WORKS diagram: the
            // same mark on the chip says "this is the step you are at" without
            // a word of overlap between the two screens.
            //
            // Its own label, so the MARK takes the accent while the words stay
            // muted -- the same split the graph's rows make. One string would
            // be one colour, and one colour here means either a shouted
            // caption or a mark that cannot follow the theme.
            // ONE label, RECOLOR: the mark takes the accent and the words stay
            // muted, the same split the graph's rows make. A second label in
            // this chip is a third child in a 236px flex row and the walk found
            // that as a segfault four stops away.
            //
            // NO WT_FLAG_ACCENT, and that is the one difference from the graph.
            // With the flag this crashed on every non-MONO accent -- the walk
            // switches theme on the sign screen with no rebuild, and accent_walk
            // repainting a RECOLOR label in that chip is what did it. The cost
            // of leaving it off is that a theme switched WHILE this screen is up
            // leaves the mark in the old accent until the next rebuild, which
            // repaint_verify does on every acknowledgement and every page turn.
            // A stale mark on a badge is the smaller of the two.
            char kb[64];
#if KISS_NARROW
            if (!hdr_words())
                snprintf(kb, sizeof kb, "%s", WT_ICON_KEY);
            else
#endif
            snprintf(kb, sizeof kb, "%s  #%02X%02X%02X %s#", WT_ICON_KEY,
                     MUT_COL.red, MUT_COL.green, MUT_COL.blue,
                     tr(STR_S_SIGNING_AS));
            lv_obj_t *c = lv_label_create(chip);
            lv_label_set_recolor(c, true);
            lv_label_set_text(c, kb);
            lv_obj_set_style_text_font(c, wt_font14(), 0);
            lv_obj_set_style_text_color(c, wt_accent(), 0);
#if KISS_NARROW
            // The 3.5in's key-only form carries no markup, so it takes the flag
            // every plain accent label takes: without it a theme switched with
            // this screen up left the key in the old accent. What crashed
            // above was the flag on a RECOLOR label, and this one is not.
            if (!hdr_words()) {
                lv_label_set_recolor(c, false);
                lv_obj_add_flag(c, WT_FLAG_ACCENT);
            }
#endif
            snprintf(buf, sizeof buf, "%02X%02X%02X%02X", fp[0], fp[1], fp[2], fp[3]);
            lv_obj_t *f = lv_label_create(chip);
            lv_label_set_text(f, buf);
            lv_obj_set_style_text_font(f, wt_font_mono14(), 0);
            lv_obj_set_style_text_color(f, INK_COL, 0);
        }
    }
#if KISS_NARROW
    // The chip took its content's width above; the right edge is the lane's.
    if (hdr_chip) {
        lv_obj_update_layout(hdr_chip);
        lv_obj_set_x(hdr_chip, SX(776) - lv_obj_get_width(hdr_chip));
    }
#endif
    // 64, not 60: the title's line box at font34 ends at y=61.
    sg_rule(0, SY(64), SCREEN_W, 1);
    // No mk_status_light(). The header chip carries the status word now, in the
    // same corner the badge used, and drawing both put "CAUTION" on top of the
    // count that says the same thing.

    // ---- STOP: the verdict is the screen, nothing else is ----------------
    // Above the hero, which is what makes that sentence true. It used to sit
    // below, so a refused transaction still got TOTAL LEAVING in 48px type
    // over the refusal -- a number the verifier had just declined to stand
    // behind, printed larger than the reason it declined.
    //
    // Worse on the STOPs that fire early. The summary is zeroed before the
    // parse, and a refusal like "too many outputs" returns before any output
    // is summed, so the biggest thing on the screen read 0 sats: the signer
    // asserting a refused transaction moves nothing. And "input amount
    // unverifiable" is precisely the case where a confident total is the one
    // claim the screen has no business making.
    //
    // Nothing was at risk -- signing is gated on status and the branch returns
    // before HOLD TO SIGN exists -- but this screen's whole job is not saying
    // things it cannot support.
    if (s_sum.status == WPSBT_STOP) {
        // Up into the band the hero used to hold, rather than leaving 86px of
        // nothing under the title where a number used to be. The reason is the
        // only content this screen has, so it begins where the eye lands. Same
        // left edge and lane as the hero it replaces; the extra height goes to
        // the reason, which is translated and is the longest string here.
        // A refusal with a remedy gets the verdict in a band and the two claims
        // -- what went wrong, what to do -- as ruled blocks below it, which is
        // the same shape every other explainer on this device uses. Without a
        // remedy the panel keeps the whole upper band: there is nothing to put
        // under it, and a short verdict floating over 230px of glass reads as a
        // screen that lost something.
        const char *body = stop_body(s_sum.reason);
        // The 3.5in's STOP stack starts 8 under the header rule, not 22, and
        // closes its gaps to 8 and 10. Scaled, the fingerprint pair and the
        // two readings under it (WRONG KEYS, WRONG PAIRING) ran 21 px past the
        // floor; these 30 px are what put the second reading back above it.
        const int stop_y = KISS_NARROW ? 50 : SY(96);
        // The verdict as a RULED block, not a red box: the left-rule shape
        // every claim on this device wears, in the STOP colour. The red
        // panel was the last bordered box on this flow and it went with the
        // others.
        // font28, not 23. This is the only sentence on the screen and the one
        // the owner is here to read; it was set one rung under the body text
        // of every explainer on the device. The lane is 728 and the longest
        // translated verdict wraps to two lines at this rung, which is what
        // the band under the title is for.
        lv_obj_t *r = sg_lbl(s_scr, tr_reason(s_sum.reason), SX(48), stop_y,
                             wt_font28(), STOP_COL);
        lv_obj_set_width(r, SX(728));
        lv_label_set_long_mode(r, LV_LABEL_LONG_WRAP);
        lv_obj_update_layout(r);
        int rh = lv_obj_get_height(r);
        lv_obj_t *vr = lv_obj_create(s_scr);
        lv_obj_remove_style_all(vr);
        lv_obj_set_pos(vr, SX(24), stop_y);
        lv_obj_set_size(vr, SX(4), rh < SY(40) ? SY(40) : rh);
        lv_obj_set_style_bg_color(vr, STOP_COL, 0);
        lv_obj_set_style_bg_opa(vr, LV_OPA_COVER, 0);
#if KISS_NARROW
        // A verdict that wraps costs the body its last line: FALSCHE KOPPLUNG
        // ran 10 px under the floor. The two gaps under it close to 4 then,
        // which is exactly that line; a one line verdict keeps 8 and 10.
        const bool stop_tight = rh > lv_font_get_line_height(wt_font28());
        int by = stop_y + (rh < SY(40) ? SY(40) : rh) + (stop_tight ? 4 : 8);
#else
        int by = stop_y + (rh < SY(40) ? SY(40) : rh) + SY(20);
#endif

        // The one refusal an ordinary owner trips, and the one this screen can
        // answer without inventing anything: both halves of the failed compare
        // are already in the summary (kiss_psbt.h), and until now they went to
        // the serial log and nowhere else.
        //
        // On a signer where EVERY passphrase is valid and a spare lives behind
        // the same words, "input is not this wallet's" nearly always means the
        // owner is standing in the wrong keys -- and the screen that says so is
        // the first place a typo three screens back can possibly surface.
        //
        // It is not the only cause, and the header this reads from says why: a
        // coordinator imported from a bare key rather than the full descriptor
        // has no true origin to write and invents one, which is byte for byte
        // what a stranger's coin looks like. So the two codes are stated as a
        // FACT -- the compare that failed -- and the body carries both readings
        // rather than picking one. Neither is guessed at.
        //
        // The silent-payment variant maps to the same translated verdict and is
        // deliberately NOT drawn here: a received SP coin carries no keypath by
        // design, so in0_fp is not what failed and two fingerprints would be
        // answering a question nobody asked.
        if (strcmp(s_sum.reason, "input is not this wallet's") == 0) {
            char ours[9], asks[9];
            snprintf(ours, sizeof ours, "%02X%02X%02X%02X",
                     s_sum.our_fp[0], s_sum.our_fp[1],
                     s_sum.our_fp[2], s_sum.our_fp[3]);
            // The corner copy of this code goes: it is the same eight
            // characters at font14, beside the card that frames them at 28.
            if (hdr_chip) { lv_obj_delete(hdr_chip); hdr_chip = NULL; }
            lv_obj_t *card;
            if (s_sum.in0_keypaths == 0) {
                // Nothing arrived to compare against, so there is no second
                // card and no mismatch to state. One centred figure, and a
                // body that says what is missing instead of what differs.
                card = wt_value_card(s_scr, tr(STR_S_SIGNING_AS), ours,
                                     SX(228), by, SX(344), true);
                body = tr(STR_S_STOP_NOFP_B);
            } else {
                snprintf(asks, sizeof asks, "%02X%02X%02X%02X",
                         s_sum.in0_fp[0], s_sum.in0_fp[1],
                         s_sum.in0_fp[2], s_sum.in0_fp[3]);
                card = wt_value_card(s_scr, tr(STR_S_SIGNING_AS), ours,
                                     SX(48), by, SX(344), true);
                wt_value_card(s_scr, tr(STR_S_STOP_ASKS), asks,
                              SX(408), by, SX(344), true);
                body = tr(STR_S_STOP_FP_B);
            }
            lv_obj_update_layout(card);
#if KISS_NARROW
            by += lv_obj_get_height(card) + (stop_tight ? 4 : 10);
#else
            by += lv_obj_get_height(card) + 20;
#endif
        }
        if (body) {
            wt_body_para(s_scr, body, by);
        } else {
            // A refusal with no remedy used to END here: one red line under
            // the title and 258px of glass down to BACK. That is the shape
            // rule 1 exists to stop, and about thirty of the reasons in
            // kiss_psbt.c land on it -- every sighash, every malformed
            // transaction, every silent-payment failure, the script that will
            // not derive again.
            //
            // The four with a body get an instruction because there IS one.
            // These get the two things that are true of all of them, which is
            // not the same as inventing a remedy: no signature was made, and
            // the only actor who can change the transaction is the one that
            // built it. That second row is what S_WHY_FOOT used to say from
            // the bottom of the caution card; it was retired there because
            // every caution grew its own action, and this screen is the case
            // where the coordinator really is the whole answer.
            //
            // Captions and marks are borrowed, not authored: SIGNATURE is the
            // row label the signed screen uses and COORDINATOR is the sign
            // help's own first fact, mark included, so the two screens agree
            // about who does what.
            const wt_fact_t f[2] = {
                { .cap = tr(STR_S_ROW_SIGNATURE), .val = tr(STR_S_STOP_NOSIG),
                  .icon = WT_ICON_SIGN },
                { .cap = tr(STR_S_HELP_F1C), .val = tr(STR_S_STOP_REDO),
                  .icon = LV_SYMBOL_SETTINGS },
            };
            wt_facts(s_scr, by, f, 2);
        }
        // Same 776 lane, so the same exit as verify.
        wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SG_BACK_X140,
                        WT_ACTION_Y, SX(140), true,
                        s_src == SRC_SD ? files_back_cb : choose_back_cb, NULL);
        return;
    }

    // ---- the hero -------------------------------------------------------
    // One number, not two. The old screen showed RECIPIENT GETS and TOTAL
    // LEAVING at the same rung and left the owner to work out which one they
    // were agreeing to.
    //
    // With ONE recipient that number is what the recipient gets, and it took a
    // bench report to get it there: the hero was send + fee, so a transaction
    // paying 10 000 with a 281 fee printed 10 281 in 48px type -- a figure that
    // appears on no coordinator screen, is in no field of the PSBT, and is not
    // the amount anyone decided to send. The reader was left comparing the
    // biggest number on the signer against a different number on the machine
    // that built the transaction. The fee is not lost by this: it has its own
    // row in the graph, its rate and its share of the send sit on this line,
    // and the input total above the graph is what the two are checked against.
    //
    // With none or several it stays send + fee, because there is no single send
    // amount to enlarge and the sum of what leaves is then the honest headline.
    // A spend with no recipient at all -- a consolidation back to yourself --
    // is the case that makes this exact: the only thing leaving is the fee, and
    // that is what the number says.
    //
    // Counted before the hero because it decides which number the hero IS, and
    // because the change count decides whether the graph draws a change strand
    // or the row that says there is none.
    int recipient_n = 0, change_n = 0;
    for (int i = 0; i < (int)s_sum.n_out && i < WPSBT_MAX_OUTS; i++)
        { if (s_sum.outs[i].is_change) change_n++; else recipient_n++; }

    const bool one_recip = (recipient_n == 1);
    uint64_t total = hero_sats();

    {
        lv_obj_t *cap = sg_lbl(s_scr, one_recip ? tr(STR_S_SENDING_CAP)
                                                : tr(STR_S_TOTAL_LEAVING),
                               SX(24), SY(72), wt_font14(), MUT_COL);
        lv_obj_set_style_text_letter_space(cap, 2, 0);

        // 86 and not 92: the hero's 52px row ended at 144 and the INPUTS /
        // OUTPUTS captions start at 150, so the biggest figure on the device
        // sat six pixels off the line naming the columns under it. Six back
        // from the header rule at 64 buys twelve, and the caption above it
        // still clears the rule by eight.
        lv_obj_t *row = lv_obj_create(s_scr);
        lv_obj_remove_style_all(row);
        lv_obj_set_pos(row, SX(24), SY(86));
        lv_obj_set_size(row, SX(760), SY(52));
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
        lv_obj_set_style_pad_column(row, SX(14), 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        wt_fmt_amount(total, a, sizeof a);
        // font_kiss_num48: digits, A to F, space and full stop. It cannot spell
        // a word, so it can never be handed a translated string by accident.
        // The total is the switch. Tapping it moves every amount on the
        // device between sats and BTC and writes the choice, which is how a
        // wallet that offers both units has always done it: the number a
        // coordinator is being compared against is the one place the question
        // comes up, and the settings page this would otherwise need a row on
        // is full to its margins.
        lv_obj_t *big = lv_label_create(row);
        lv_label_set_text(big, a);
        lv_obj_set_style_text_font(big, wt_font_num48(), 0);
        lv_obj_set_style_text_color(big, INK_COL, 0);
        wt_denom_bind(big);

        lv_obj_t *unit = lv_label_create(row);
        lv_label_set_text(unit, wt_denom_unit());
        lv_obj_set_style_text_font(unit, wt_font23(), 0);
        lv_obj_set_style_text_color(unit, INK_COL, 0);
        wt_denom_bind(unit);

        // ONE UNIT, and it is the one the owner picked. This row printed the
        // amount twice -- "4 200 000 sats" beside "0.04200000 BTC" -- on a
        // device whose SETTINGS page has a DENOMINATION row that was already
        // answered. The defence was that a coordinator counting the other way
        // has to be checked against this line, and that is true one tap away:
        // dtab_tx prints "= 0.04200000 BTC" at font28 in ink on DETAILS >
        // TRANSACTION and says in its own comment that this is what it is for.
        //
        // The LOOP is what the second number was really buying. Every amount on
        // this screen is bound to wt_denom_bind, so a tap flips the unit across
        // the device and writes the choice -- and nothing said so, which made
        // the duplicate an accidental hint rather than a fact. This is the mark
        // NETWORK and ADDRESS TYPE wear for "tapping changes this in place",
        // now beside the value it changes here too.
        //
        // It is also the ONLY sign left: SETTINGS had a DENOMINATION row whose
        // own sub-line read "or tap an amount", which is a control three
        // screens away teaching the faster one. The row is gone and this mark
        // is what it left behind.
        lv_obj_t *lp = wt_lbl(row, LV_SYMBOL_LOOP, 0, 0, wt_font23(),
                              wt_accent());
        lv_obj_add_flag(lp, WT_FLAG_ACCENT);
        (void)b;

        // The network badge is NOT on this row. It was, for one build, and the
        // gate caught what the single-recipient frame could not show: with a
        // 4 200 000 hero and twenty inputs this row is 720px of content in a
        // 760px lane, so the badge ran straight into the caution chip at 738.
        // It lives on the title line now, in the empty middle both layouts
        // leave between the filename and the corner.

        // NO FEE RATE HERE. "7.0 sat/vB, 1.6% of what you send" was promoted
        // onto this row to answer "is that a lot", and it answered it in
        // font14 against a font48 figure, on the busiest line of the busiest
        // screen. Two things make it a duplicate: dtab_tx builds the identical
        // string on DETAILS, one tap away on this same band; and the
        // percentage that MATTERS already raises the HIGH FEE caution row, so
        // the bar says "is that a lot" in a place the eye cannot miss and the
        // owner has to acknowledge.
        //
        // What is left on this row is the amount, its unit, and the same amount
        // in the other unit. Three facts about one number.
    }

    // ---- the caution bar -------------------------------------------------
    // One row tall, whatever the count, and it never takes the panels' place.
    // The rows themselves are a page away (cautions_screen); what stays here is
    // the reason nearest the top of caution_rows' priority order, plus how many
    // more there are, plus the way in. A flagged transaction and a clean one
    // now differ by 52px of bar -- not by whether the owner is shown where the
    // coins are going.
    //
    // The single-caution case still acks in place: one reason, one ack, no
    // navigation, which is the shape most flagged transactions actually have.
    if (np) {
        bool all_done = (s_ack_flags & caution_all_bits(s_sum.caution_flags))
                        == caution_all_bits(s_sum.caution_flags);
        // The graph owns 172..282, so the bar sits in the band the facts strip
        // used to hold. A RULED row now, not a bordered panel -- hairlines
        // above and below, the mark and the sentence between them, and the
        // control at the right unboxed like the band's own actions. Same
        // 475px text box, which is what keeps the string clear of the
        // control's lane.
        lv_obj_t *bar = lv_obj_create(s_scr);
        lv_obj_remove_style_all(bar);
        lv_obj_set_pos(bar, SX(24), SG_BAR_Y_G);
        lv_obj_set_size(bar, SX(752), SG_BAR_H);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
        sg_rule(SX(24), SG_BAR_Y_G - 1, SX(752), 1);
        sg_rule(SX(24), SG_BAR_Y_G + SG_BAR_H, SX(752), 1);
        // The MARK keeps the amber -- see the row page's own mark for the rule
        // and for what running a glyph through wt_ink_for looked like.
        sg_lbl(bar, all_done ? LV_SYMBOL_OK : LV_SYMBOL_WARNING, SG_PAD, SY(7),
               wt_font23(), all_done ? OK_COL : WARN_COL);
        // "+N" carries the rest of the list without a string to translate: the
        // header chip already states the total, so this only has to say that
        // the one line shown is not all of it.
        if (np > 1) snprintf(buf, sizeof buf, "%s   +%u", parts[0], (unsigned)(np - 1));
        else        snprintf(buf, sizeof buf, "%s", parts[0]);
        lv_obj_t *t = lv_label_create(bar);
        lv_obj_set_pos(t, SX(52), SY(8));
        lv_obj_set_style_text_color(t, all_done ? MUT_COL : INK_COL, 0);
        // See the row page's own note: 30, because a caution is a sentence and
        // 24 could only ever hold font14. The bar is 44 tall and this starts at
        // 8, so the line box ends at 38 with 6 to spare.
        wt_note_fit(t, buf, SX(491) - SX(16), SY(30));
        // The sentence is the LINK, not the bar: the bar carries the ack
        // control too, and a tap that could either explain a word or approve
        // a caution is a tap nobody should have to aim.
        const int cterm = caution_term(bits[0]);
        if (cterm >= 0) {
            lv_obj_add_flag(t, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_ext_click_area(t, 8);
            lv_obj_add_event_cb(t, caution_term_cb, LV_EVENT_CLICKED,
                                (void *)(intptr_t)cterm);
        }

        lv_obj_t *ctl;
        if (np == 1 && !all_done) {
            ctl = wt_word_action(bar, LV_SYMBOL_OK, tr(STR_C_I_UNDERSTAND),
                                 true, wt_accent(), true, row_ack_cb,
                                 (void *)(uintptr_t)bits[0]);
        } else if (np == 1) {
            // One caution, already acknowledged: the spent tick, in place.
            // REVIEW here opened a page whose only content was this same
            // sentence with this same tick.
            ctl = wt_word_action(bar, LV_SYMBOL_OK, NULL, true, OK_COL,
                                 false, NULL, NULL);
        } else {
            // A direction, so the arrow trails the word: the rows live on a
            // page of their own.
            ctl = wt_word_action(bar, LV_SYMBOL_RIGHT, tr(STR_S_C_REVIEW),
                                 false, wt_accent(), true,
                                 cautions_open_cb, NULL);
        }
        lv_obj_align(ctl, LV_ALIGN_RIGHT_MID, -SG_PAD, 0);
    }

    // ---- the outputs ------------------------------------------------------
    // Drawn on EVERY verify screen. There is no status, no count of warnings
    // and no acknowledgement state that removes them; that was the defect.
    {
        // ---- the bundle graph --------------------------------------------
        // The input amounts live on the DETAILS struct, not the summary, so
        // this is the first verify-side call to kiss_psbt_details(). If it
        // refuses -- it cannot here, the STOP branch returned already -- the
        // graph still draws, as one strand carrying the whole input side. A
        // graph that understates how many coins are being spent would be worse
        // than no graph, so the fallback overstates nothing: one strand, one
        // total, and the caption counts from the summary either way.
        wpsbt_details_t det;
        const bool have_det = (kiss_psbt_details(&det) == 0);

        wt_strand_t in[WT_BUNDLE_MAX], out[WT_BUNDLE_MAX];
        size_t n_in = 0, n_out = 0;
        uint64_t max_sats = 0;

        // Every caution that has a strand, drawn rather than only written. The
        // strand IS the thing the bar below is talking about, so it wears
        // WT_WARN and the words stop being the only place it is said.
        //
        // Linking takes EVERY input, including the elided group: the reason is
        // the convergence on one junction and no single coin is more
        // responsible for it than another. A dust coin is the opposite case,
        // one named coin, so it is flagged per strand below.
        const bool in_all = (s_sum.caution_flags & WPSBT_C_MERGE_INS) != 0;
        // A coin small enough to be somebody else's marker. Only where a strand
        // is ONE coin: the elided group is a total, and amber on it would claim
        // every coin folded into it is dust.
        #define IN_DUST(v) (in_all || ((s_sum.caution_flags & WPSBT_C_DUST_INPUT) \
                                       && (v) > 0 && (v) < WPSBT_PRIVACY_SATS))

        char gbuf[64];
        if (have_det && det.n_in) {
            // Five rows at any coin count. Above five: the first two, the
            // elided middle, the last two.
            //
            // Both of the group's numbers come from figures the verifier
            // stands behind rather than from the rows on screen. The count is
            // the summary's n_in, which is the real input count; the total is
            // in_sats less the four drawn. That matters because ins[] holds at
            // most WPSBT_MAX_INS, so a twenty input spend has sixteen entries
            // here -- summing what is in the array would understate the middle
            // by four coins, and a graph that quietly loses value is worse than
            // one that does not draw.
            //
            // The consequence of the same cap: above sixteen inputs the "last
            // two" are the last two HELD, not the last two spent. They are real
            // amounts of real coins in this transaction and nothing on screen
            // claims an ordering, so this is a narrowing, not a fiction.
            //
            // Four held entries is the floor for eliding at all: below it there
            // is no "first two and last two" to draw, so a short ins[] under a
            // large n_in draws the rows it actually has rather than indexing
            // off the end of the array to satisfy a shape.
            const uint32_t total_n = s_sum.n_in ? s_sum.n_in : det.n_in;
            if (total_n <= 5 || det.n_in < 4) {
                for (uint32_t i = 0; i < det.n_in && n_in < WT_BUNDLE_MAX; i++)
                    in[n_in++] = (wt_strand_t){ .sats = det.ins[i].sats,
                                                .flagged = IN_DUST(det.ins[i].sats) };
            } else {
                const uint32_t last = det.n_in - 1;
                uint64_t shown = det.ins[0].sats + det.ins[1].sats
                               + det.ins[last - 1].sats + det.ins[last].sats;
                uint64_t hidden = s_sum.in_sats > shown ? s_sum.in_sats - shown : 0;
                snprintf(gbuf, sizeof gbuf, tr(STR_S_BUNDLE_MORE_FMT),
                         (unsigned)(total_n - 4));
                in[n_in++] = (wt_strand_t){ .sats = det.ins[0].sats,
                                            .flagged = IN_DUST(det.ins[0].sats) };
                in[n_in++] = (wt_strand_t){ .sats = det.ins[1].sats,
                                            .flagged = IN_DUST(det.ins[1].sats) };
                in[n_in++] = (wt_strand_t){ .sats = hidden, .label = gbuf,
                                            .flagged = in_all,
                                            .is_group = true,
                                            .group_n = (uint16_t)(total_n - 4) };
                in[n_in++] = (wt_strand_t){ .sats = det.ins[last - 1].sats,
                                            .flagged = IN_DUST(det.ins[last - 1].sats) };
                in[n_in++] = (wt_strand_t){ .sats = det.ins[last].sats,
                                            .flagged = IN_DUST(det.ins[last].sats) };
            }
        }
        // One coin IS the total, so the row says so. The caption line's middle
        // slot stays empty in that case -- printing the figure again 40px above
        // its own row is the same number twice -- and the word was the half of
        // that block the row was actually missing.
        if (n_in == 1) in[0].label = tr(STR_S_IN_TOTAL);
        if (!n_in) {
            // The fallback strand is the whole input side, so it can only carry
            // a caution that is about the whole input side.
            in[0] = (wt_strand_t){ .sats = s_sum.in_sats, .flagged = in_all };
            n_in = 1;
        }
        #undef IN_DUST

        // Recipients, then the fee, then change: the order every frame draws
        // and the order the sentence "amount plus fee, and what comes back"
        // is read in.
        //
        // Every row wears the glossary's mark for what it is: OUTPUTS on a
        // recipient, FEE RATE's scissors on the fee, CHANGE's loop on change.
        // That is what the bench was asking for when it said the fee is white
        // and the change is coloured -- the colours DO mean something (ink
        // leaves your control, the accent comes back to you, mute is a coin
        // waiting for its signature), but the send and the fee both leave, so
        // both are ink and colour alone could never tell them apart. The mark
        // does, at a glance, and it is the same mark the page one tap away
        // teaches the word with.
        //
        // Own buffers, alive until wt_bundle() has read them: the strand array
        // holds POINTERS, and the shared `buf` is written again before the
        // graph is built -- see the change row below, which learned this the
        // hard way.
        //
        // The recipient row goes bare when there is only ONE recipient: the
        // hero four lines above is that row's own amount and already carries
        // the words, and the same phrase twice in a 300px column is the legend
        // arguing with the headline. What is left is the number, which is not
        // a repeat -- it is the term in the sum the reader checks the fee with.
        // With several recipients the words come back, because then the hero is
        // a total and no single row owns it.
        // The recipient row is the MARK alone. It carried "RECIPIENT GETS" on
        // every row at every count, so a three recipient spend printed the same
        // two words three times down a 344px column -- and the rows that are
        // NOT recipients are the ones a reader has to tell apart, which is what
        // the fee's scissors and the change's return arrow already do. What is
        // left is the rule the house style already states: prefer a mark to a
        // word wherever the mark is unambiguous. The word is still on the
        // screen once, in the caption over the hero, which is where a single
        // recipient's amount is named anyway.
        // cbuf and rbuf are the long ones: a mark, a term of up to 63 bytes of
        // translated text, and the owner tag in brackets after it. 80 could
        // not hold the worst case and -Wformat-truncation said so -- on the
        // device compiler, which is the only lane that implements it.
        char fbuf[80], cbuf[104], rbuf[104];
        // The fee says UNVERIFIED for as long as some input amount is only
        // claimed: the caution row is accepted once, this stays on the glass.
        const bool fee_unv = (s_sum.caution_flags & WPSBT_C_UNVERIFIED_AMT) != 0;
        snprintf(fbuf, sizeof fbuf, "%s",
                 tr(fee_unv ? STR_S_FEE_UNVERIFIED : STR_S_FEE));
        // The change strand does NOT name its address index. It did, on every
        // transaction, so an ordinary spend carried "#0" beside the word
        // CHANGE -- a number that means nothing until it means everything.
        // Then it was narrowed to the out-of-reach case, and that is where it
        // stopped being this row's job at all: the caution says "change out of
        // reach #99999" in full, and no signature is possible until every
        // caution has been acknowledged, so the owner cannot reach the slide
        // without having read the number. A value next to a value is what the
        // copy rule cuts.
        //
        // It also cannot live here any more. This label is RECOLOR markup so
        // the mark can take the accent while the words stay muted, and '#'
        // opens a colour run -- an index inside it ends the run early and
        // paints the digits the mark's colour by accident.
        //
        // BOTH words carry the OWNER TAG, and that is the whole point of the
        // pair. CHANGE is the real term and it stays -- an owner meets it in
        // every coordinator, and the paraphrase that used to head this column
        // taught nobody anything -- but the term only says "this is mine" to a
        // reader who already knew. The owner read this screen and said so in
        // those words: it lists the outputs and does not say which of them are
        // theirs.
        //
        // FIRST PERSON, and it is the one string on the glass that is. Every
        // other line here speaks TO the owner -- "THIS ADDRESS IS YOURS" on
        // RECEIVE, "%u TO YOU" on the DETAILS header -- and the second-person
        // form of this tag was drawn on the screen, read, and rejected. It is
        // what Electrum Mobile writes beside the same outputs, which is where
        // the owner met it, and a tag is not a sentence: the row is a list of
        // destinations and this one is labelled the way a reader would label
        // their own. Do not "fix" it back into the house voice.
        //
        // Its own key rather than a word lifted out of one of those sentences,
        // because a row with ~150px beside a mono23 amount takes a word and
        // every candidate on the device is a clause.
        snprintf(cbuf, sizeof cbuf, "%s (%s)", gloss_term(2),
                 tr(STR_S_BUNDLE_MINE));
        // The OTHER half of the wallet. An output on a receive address is
        // ours and re-derives, so the verifier passes it and the row used to
        // read CHANGE -- about a destination that is not change. It gets the
        // word RECEIVE, which is the title of the screen that hands those
        // addresses out, and the same tag: what the reader needs from this
        // row is that the money is theirs either way.
        snprintf(rbuf, sizeof rbuf, "%s (%s)", tr(STR_R_T),
                 tr(STR_S_BUNDLE_MINE));
        for (int i = 0; i < (int)s_sum.n_out && i < WPSBT_MAX_OUTS
                        && n_out < WT_BUNDLE_MAX; i++) {
            if (s_sum.outs[i].is_change) continue;
            // With one recipient the address gets its own full width line under
            // the graph, at mono23, which is the frame and the more legible of
            // the two. With more than one, the graph is the ONLY place an
            // address can appear -- a single line below it could name the first
            // and no other -- so every row carries its own.
            // EVERY recipient carries its words and its address, at any count.
            // The single case used to go bare here because the hero above was
            // its amount and a card below was its address -- and that card is
            // what made this screen two layouts.
            out[n_out++] = (wt_strand_t){ .sats  = s_sum.outs[i].sats,
                                          .mark  = GLOSS_ICONS[1],
                                          .role  = WT_STRAND_SEND,
                                          .known = kiss_payee_seen(s_sum.outs[i].addr),
                                          .addr  = s_sum.outs[i].addr };
            // A silent payment used to claim its on-chain address here, in a
            // paragraph under its own row. That row cost the column its last
            // line: amount + paragraph + fee + change is 4 rows in a band that
            // holds 3, so every SP send scrolled and the read-to-the-end gate
            // held HOLD TO SIGN until the column had been dragged -- the SP
            // case, on a screen whose first job is saying a signature is
            // armed. The note lives on the DETAILS page now, beside the SP
            // output's address, where a reader who wants the raw facts has
            // already come.
        }
        if (n_out < WT_BUNDLE_MAX)
            out[n_out++] = (wt_strand_t){ .sats  = s_sum.fee_sats,
                                          .mark  = GLOSS_ICONS[4],
                                          .label = fbuf,
                                          .role  = WT_STRAND_FEE,
                                          // The strand is already as thick as
                                          // its share; amber is what says that
                                          // share is the thing being flagged.
                                          .flagged = fee_unv ||
                                                     (s_sum.caution_flags
                                                      & WPSBT_C_HIGHFEE) != 0 };
        for (int i = 0; i < (int)s_sum.n_out && i < WPSBT_MAX_OUTS
                        && n_out < WT_BUNDLE_MAX; i++) {
            if (!s_sum.outs[i].is_change) continue;
            // Per OUTPUT, not per transaction: kiss_psbt.c raises these while
            // walking the outputs, so with two change outputs the amber belongs
            // on the one that earned it. Dust and tiny are read off this
            // output's own amount, and out of reach off its own index.
            const uint64_t cv = s_sum.outs[i].sats;
            const bool ch_bad =
                ((s_sum.caution_flags & WPSBT_C_GAP_CHANGE)
                 && s_sum.outs[i].index >= s_sum.outs[i].gap_floor) ||
                ((s_sum.caution_flags & (WPSBT_C_DUST_CHANGE | WPSBT_C_SMALL_CHANGE))
                 && cv > 0 && cv < WPSBT_PRIVACY_SATS);
            out[n_out++] = (wt_strand_t){ .sats  = cv,
                                          .mark  = GLOSS_ICONS[2],
                                          // CHANGE (YOURS), or RECEIVE
                                          // (YOURS) when the output landed on
                                          // the other branch. The MARK and the
                                          // accent are the same for both: the
                                          // subject of the row is money coming
                                          // back to the owner, and the word is
                                          // what separates the two ways it can.
                                          .label = s_sum.outs[i].branch ? cbuf
                                                                        : rbuf,
                                          .role  = WT_STRAND_CHANGE,
                                          .flagged = ch_bad };
        }
        // A transaction that leaves nothing behind says so on the row where
        // change would have been, rather than by having one row fewer. The
        // missing row is the fact.
        // Its own buffer, not the shared one: this string is handed to the graph
        // as a POINTER and read when the widget draws, which is after the next
        // snprintf into buf. Sharing it printed the input caption on the output
        // row -- "0  SPENDING 20 OF YOUR COINS" where the change would be.
        char nbuf[64];
        if (!change_n && n_out < WT_BUNDLE_MAX) {
            snprintf(nbuf, sizeof nbuf, tr(STR_S_BUNDLE_NOCHANGE_FMT),
                     (unsigned)s_sum.n_in);
            out[n_out++] = (wt_strand_t){ .label = nbuf, .role = WT_STRAND_FEE,
                                          .note_only = true };
        }

        // One scale for the whole graph, taken across both sides, so a strand's
        // thickness means the same thing wherever it is.
        for (size_t i = 0; i < n_in; i++)
            if (in[i].sats > max_sats) max_sats = in[i].sats;
        for (size_t i = 0; i < n_out; i++)
            if (out[i].sats > max_sats) max_sats = out[i].sats;

        snprintf(buf, sizeof buf, tr(STR_S_BUNDLE_IN_FMT), (unsigned)s_sum.n_in);
        snprintf(s_graph_cap_rest, sizeof s_graph_cap_rest, "%s", buf);
        // 146, not 150. This line names the two columns and sat four pixels
        // off the first row of one of them. The air comes from ABOVE it, not
        // from moving the graph: the graph's y moves every output row with it,
        // and those rows are what a finger and the walk both aim at. The hero
        // ends at 138, so eight above and eleven below is the balance -- and
        // nothing below this line moved at all.
        // font23, not font14. These name the two columns the whole screen is
        // made of, and font14 is for MARKS -- chip labels, unit suffixes,
        // chevrons. The line already stands as tall as the mono23 total that
        // shares it, so the rung costs no height on the screens that carry one.
        // The COUNT takes the accent, the word and its brackets do not. Same
        // RECOLOR split the graph's rows make, and the same way round: the
        // label's own colour is the accent so WT_FLAG_ACCENT repaints it, and
        // the muted halves are pinned in markup, which cannot go stale.
        //
        // The digits are FOUND rather than formatted in, because the caption is
        // a translated format and only English can be assumed to put the number
        // where English puts it. snprintf gives the finished line; the number is
        // then located in it. It also survives the caption becoming SIGNING and
        // ALL n COINS SIGNED, which carry no markup and simply render in the
        // label's colour -- the accent, which is what a signature is drawn in.
        char capm[192], num[16];
        snprintf(num, sizeof num, "%u", (unsigned)s_sum.n_in);
        const char *at = strstr(buf, num);
        if (at) {
            // The BRACKETS come with the number. "(1)" is one mark and reads as
            // one, so lighting the digit and leaving its brackets grey split a
            // thing that is not two things. Walked out from the digits rather
            // than assumed: a locale that writes the count without brackets
            // simply lights the digits, which is what it had before.
            const char *lo = at, *hi = at + strlen(num);
            while (lo > buf && (lo[-1] == '(' || lo[-1] == '[')) lo--;
            while (*hi == ')' || *hi == ']') hi++;
            snprintf(capm, sizeof capm, "#%02X%02X%02X %.*s#%.*s#%02X%02X%02X %s#",
                     MUT_COL.red, MUT_COL.green, MUT_COL.blue,
                     (int)(lo - buf), buf, (int)(hi - lo), lo,
                     MUT_COL.red, MUT_COL.green, MUT_COL.blue, hi);
        } else {
            snprintf(capm, sizeof capm, "%s", buf);
        }
        lv_obj_t *lc = sg_lbl(s_scr, capm, SX(24), SY(146), wt_font23(), wt_accent());
        lv_label_set_recolor(lc, true);
        lv_obj_add_flag(lc, WT_FLAG_ACCENT);
        lv_obj_set_style_text_letter_space(lc, 2, 0);
        s_graph_cap = lc;      // becomes SIGNING, then ALL %u COINS SIGNED
        // "SPENDING 3 OF YOUR COINS" is the first line on this screen that uses
        // a word a newcomer has to be taught, and it had nothing to tap. The
        // chip goes after the caption's MEASURED width rather than a guessed x,
        // because the caption is a formatted translation -- 160 bytes of it in
        // Cyrillic -- and clamped short of the outputs caption at 464 so the
        // widest locale cannot push it into the other half of the row.
        //
        // Measured off the WIDEST text this one label will ever hold, not the
        // text it holds now. It is s_graph_cap: the hold turns it into SIGNING
        // and the signature turns it into SIGNED, and "ONDERTEKEND" is wider
        // than "INPUTS (1)". Measuring only the resting caption put the chip
        // 8px inside the signed word in nl, ru and hr -- on a frame that exists
        // for 1.6 seconds, which is why the 21-locale gate found it and no
        // amount of looking at the English screen would have.
        lv_obj_update_layout(lc);
        int capw = lv_obj_get_width(lc);
        int capw_short = capw;         // the same, without ALL n COINS SIGNED
        s_cap_short = false;
        {
            char alt[64];
            const char *cands[3];
            snprintf(alt, sizeof alt, tr(STR_S_ALL_SIGNED_FMT), (unsigned)s_sum.n_in);
            cands[0] = sg_word(STR_S_SIGNING);
            cands[1] = sg_word(STR_S_SIGNED_T);
            cands[2] = alt;
            for (int c = 0; c < 3; c++) {
                lv_point_t p;
                lv_text_get_size(&p, cands[c], wt_font23(), 2, 0,
                                 LV_COORD_MAX, LV_TEXT_FLAG_NONE);
                if (p.x > capw) capw = p.x;
                if (c < 2 && p.x > capw_short) capw_short = p.x;
            }
        }
        // ---- the input total, at the rung the outputs are read at ----------
        //
        // What came in is the only figure that says whether the fee is the fee:
        // in, less what goes out, IS the fee, and a reader who cannot see the
        // first number cannot check the last one. It was mono14 and muted, the
        // smallest text on the screen, and above one input it was not on the
        // screen at all -- five coins drew five amounts and never their sum, so
        // the check was a page away behind DETAILS on the one screen whose job
        // is catching a transaction that lies about itself.
        //
        // Here only when the graph draws a BREAKDOWN. With a single input strand
        // that row is already the total, and wt_bundle sets it at mono23 for
        // exactly that reason -- printing it again 40px above would be the same
        // number twice.
        //
        // Next to the caption it belongs to, past its "?", and never past 448:
        // WHERE IT GOES starts at 464, and a figure right aligned against that
        // reads as the first line of the other column instead of the last of
        // this one. Placed on the caption's BASELINE rather than its top,
        // because these are two faces of different heights and a shared top
        // edge is not a shared line.
        //
        // Measured BEFORE the chip is placed, and the chip's clamp comes off
        // it. The clamp was a flat 424, chosen when nothing but the caption
        // shared this half of the row; leaving it there let a wide locale push
        // the "?" onto the number. Which of the two gives way is not a
        // question: the chip explains a word, and this is half the arithmetic
        // the screen exists for.
        char intot[32] = "";
        int tot_w = 0, tot_x = 0, tot_y = 0, tot_unit_w = 0, tot_cap_w = 0;
        if (n_in > 1) {
            lv_point_t ts;
            const lv_font_t *f14 = wt_font23(), *f23 = wt_font_mono23();
            wt_fmt_amount(s_sum.in_sats, intot, sizeof intot);
            lv_text_get_size(&ts, intot, f23, 0, 0, LV_COORD_MAX,
                             LV_TEXT_FLAG_NONE);
            tot_w = ts.x + 12;
            // ...and the UNIT, which nothing on the input side carried. The
            // column under this figure is five bare numbers with no word near
            // them, and the only "sats" on the screen was beside the hero --
            // a different figure, four lines up, in a different face. It came
            // back from the bench as "what are they, sat amounts?".
            //
            // Here and not on every row: this is the head of the column and the
            // sum of everything under it, so one word labels all five. Measured
            // into tot_w so the chip clamp below still knows how wide this half
            // of the caption line is.
            lv_text_get_size(&ts, wt_denom_unit(), f14, 0, 0, LV_COORD_MAX,
                             LV_TEXT_FLAG_NONE);
            tot_unit_w = ts.x + 8;
            tot_w += tot_unit_w;
            // ...and the word TOTAL in front of it. It was a bare figure
            // floating between the caption and the graph with nothing saying
            // what it was -- the reader had to work out that a number beside
            // "INPUTS (5)" is their sum. The gap it sits in is not decoration
            // either: the caption becomes ALL 5 COINS SIGNED, so the lane is
            // measured against the widest word it will ever hold and the
            // figure has to start past it.
            lv_text_get_size(&ts, tr(STR_S_IN_TOTAL), f14, 0, 0, LV_COORD_MAX,
                             LV_TEXT_FLAG_NONE);
            tot_cap_w = ts.x + 8;
            tot_w += tot_cap_w;
            tot_y = SY(146) + (lv_font_get_line_height(f14) - f14->base_line)
                        - (lv_font_get_line_height(f23) - f23->base_line);
        }
        // ---- the caption line, in three slots -----------------------------
        // INPUTS pinned left, the TOTAL centred, OUTPUTS pinned right. It was
        // INPUTS at 24, OUTPUTS at a hardcoded 464 and the total at "caption
        // width + 42" -- and that 42 was a slot reserved for a chip that has
        // since been deleted, so the one figure between the two captions
        // landed wherever the widest translation of the word SIGNED left it.
        // Three anchors now, and the middle one is measured against the other
        // two rather than against a leftover.
        //
        // OUTPUTS keeps the same right edge whether or not a page counter
        // exists, so the word does not move when a transaction gains a page.
        // Its lane clears the counter, and the counter clears the LOCK that
        // lands at 748 on this row once there is a signature.
        // OUTPUTS, which is what it is called. This read "WHERE IT GOES" --
        // a plain English paraphrase, over a column whose own rows carry the
        // OUTPUTS mark, opposite a caption saying INPUTS, on a screen whose
        // DETAILS deck has a tab called OUTPUTS and a glossary one tap away
        // that teaches the word. The paraphrase taught nothing and the reader
        // had to learn the real word somewhere else regardless.
        //
        // From the glossary's own line rather than a key of its own: the term
        // is already translated 21 times and gloss_term(2) has been lifting
        // CHANGE out of it for as long as the change row has existed.
        lv_obj_t *rc = sg_lbl(s_scr, gloss_term(1), 0, SY(146),
                              wt_font23(), MUT_COL);
        lv_obj_set_style_text_letter_space(rc, 2, 0);
        lv_obj_update_layout(rc);
#if KISS_NARROW
        lv_point_t cnt;
        lv_text_get_size(&cnt, "9/9", wt_font_mono23(), 0, 0, LV_COORD_MAX,
                         LV_TEXT_FLAG_NONE);
        const int out_x = SG_CNT_R - cnt.x - 12 - lv_obj_get_width(rc);
#else
        const int out_x = SG_CAP_R - SG_CAP_CNT - lv_obj_get_width(rc);
#endif
        lv_obj_set_x(rc, out_x);
        // capw is the WIDEST the left caption will ever be -- it becomes
        // SIGNING and then ALL n COINS SIGNED -- so the centre does not move
        // when the word under the finger changes.
#if KISS_NARROW
        // ...except where reserving ALL n COINS SIGNED leaves the figure no
        // room even bare: in Russian the total landed on OUTPUTS. The caption
        // then says SIGNED alone when the signature lands -- every strand is
        // in the accent by then and the count is on the line before it -- and
        // only that shorter word is reserved.
        {
            const int bare = tot_w - tot_unit_w - tot_cap_w;
            if (tot_w && SX(24) + capw + 12 + bare > out_x - 12 &&
                SX(24) + capw_short + 12 + bare <= out_x - 12) {
                capw = capw_short;
                s_cap_short = true;
            }
        }
#endif
        // SX(24), where the caption actually starts on every canvas: the bare
        // 24 spent 10 px of a middle slot the 3.5in has none to spare in, and
        // on the larger boards it centred the figure against an edge the
        // caption is not at.
        const int mid_l = SX(24) + capw + 12, mid_r = out_x - 12;
        // The middle slot SHEDS rather than overflows. Twenty coins make the
        // left caption ALL 20 COINS SIGNED and the figure seven digits wide, so
        // the three parts stopped fitting between the two column heads and the
        // unit landed on the word OUTPUTS -- which the overlap gate caught.
        // The UNIT goes first: the hero four lines up is the same denomination
        // and says it in full, so it is the most redundant of the three. The
        // word TOTAL goes second, and only when the line genuinely cannot hold
        // it -- it is the half that says what the figure IS, which is the whole
        // reason the figure stopped floating. The figure never goes.
        if (tot_w > mid_r - mid_l && tot_unit_w) {
            tot_w -= tot_unit_w;
            tot_unit_w = 0;
        }
        if (tot_w > mid_r - mid_l && tot_cap_w) {
            tot_w -= tot_cap_w;
            tot_cap_w = 0;
        }
        tot_x = mid_l + (mid_r - mid_l - tot_w) / 2;
        if (tot_x + tot_w > mid_r) tot_x = mid_r - tot_w;
        if (tot_x < mid_l) tot_x = mid_l;      // nothing left to shed
        s_coins_chip_x = mid_l;

        // With one recipient the address card takes the band under the graph.
        // With several there is no card -- every destination is a row up here
        // instead -- so the graph takes that band back and shows more of them,
        // which is the difference between a column an owner scrolls once and
        // one they scroll four times to clear the read-to-the-end gate.
        // TWO heights, not three: with a caution bar under it and without.
        // The third existed only to leave room for the address card below the
        // graph, and the card is gone -- every destination rides its strand.
        const int gh = np ? SG_GRAPH_H_C : SG_GRAPH_H;
        lv_obj_t *bg = wt_bundle(s_scr, SX(24), SG_GRAPH_Y, SX(752), gh,
                                 in, n_in, out, n_out, max_sats);
        s_graph = bg;

        // The page the owner was on, restored before anything reads the graph:
        // repaint_verify rebuilds this widget on every acknowledgement and on
        // the gate itself, and a reader sent back to page 1 by the act of
        // acknowledging a caution would have to walk the list twice.
        if (s_out_page) wt_bundle_page_set(bg, s_out_page);

        // The read-to-the-end gate, unchanged in every respect that matters:
        // the same question, measured the same way, with the same answer. Only
        // what it is asked OF moved, from a scroll offset to a page number.
        //
        // It is why outputs are never elided. A destination folded into a group
        // strand would be a recipient hidden where no page lists it, which is
        // the exact failure this gate was built to stop -- one honest
        // destination on top and a second one under it, signed on a glance.
        if (wt_bundle_pages(bg) <= 1)
            s_recip_seen = true;            // nothing hidden: nothing to demand
        // Recipients are the first rows; the fee and our own change follow.
        // When the last recipient is already on page 1, what is below the
        // fold is ours, and a shared send (three outputs and a caution bar)
        // no longer makes the owner hunt for a page to unlock the slide.
        else if (recipient_n > 0 && wt_bundle_row_page(bg, recipient_n - 1) == 0)
            s_recip_seen = true;

        // Every output row is the tap target for its own full address. With
        // several recipients that was reachable from nowhere on this screen.
        wt_bundle_addr_tap(bg, addr_tap_cb);

        // The page counter, on the caption line the graph already has. "2/3" --
        // N_PARTS_FMT, digits and a slash, deliberately locale neutral and
        // already the QR part counter.
        //
        // mono23 in the ACCENT, not font14 muted. It was declared a counter and
        // sized as one, and a counter is the wrong thing for it to be: it is
        // the only thing on the screen that says destinations exist below the
        // fold, and the read-to-the-end gate will not arm the slide until they
        // have been seen. So it is a figure the reader is meant to act on, and
        // it wears the accent every other control on this screen does.
        //
        // Its baseline, not its top: this shares a line with a font14 caption
        // and the two faces have different heights, exactly as the input total
        // 40 lines down does.
        if (wt_bundle_pages(bg) > 1) {
            char pc[16];
            snprintf(pc, sizeof pc, tr(STR_N_PARTS_FMT),
                     wt_bundle_page(bg) + 1, wt_bundle_pages(bg));
            const lv_font_t *pf14 = wt_font23(), *pf23 = wt_font_mono23();
            const int py = SY(146) + (lv_font_get_line_height(pf14) - pf14->base_line)
                               - (lv_font_get_line_height(pf23) - pf23->base_line);
            lv_obj_t *pl = s_page_lbl = sg_lbl(s_scr, pc, 0, py,
                                               pf23, wt_accent());
            lv_obj_add_flag(pl, WT_FLAG_ACCENT);
            lv_obj_update_layout(pl);
            // Right-aligned at 738, not 776: the LOCK that marks a signed
            // graph sits at 748 on this same row, and it is built in a state
            // this one is not, so a counter measured against the margin lands
            // on it the moment both appear. 10 clear of it, always.
            lv_obj_set_x(pl, (KISS_NARROW ? SG_CNT_R : SX(738)) - lv_obj_get_width(pl));
        }

        // AFTER the graph, deliberately. The chip's box runs 144..174 and the
        // graph starts at 172, so a chip built before it is two pixels under a
        // later sibling that covers the whole width -- it drew correctly, and
        // every press went to the graph. The frame cannot show this: the chip
        // is right there, in the right place, and simply does nothing.
        // NO CHIP HERE. It defined "input" -- a glossary term, and the
        // glossary is one tap away behind DETAILS with the other seven. Three
        // "?" scattered through the content of the screen that matters most is
        // the shape being removed; what a reader needs at this moment is the
        // graph, not a definition of the word above it.
        (void)s_coins_chip_x;

        // The input total, here for the same reason and measured above for it:
        // the graph's box begins at SG_GRAPH_Y - BPAD = 156 and this figure's
        // line box reaches 174, so built before the graph it is a figure under
        // a sibling that covers the whole width. It is a CONTROL -- every
        // amount on this device flips the unit -- so that is not cosmetic:
        // built first it rendered perfectly and swallowed every press. Fourth
        // time in this file. The walk taps it now.
        if (tot_w) {
            if (tot_cap_w)
                sg_lbl(s_scr, tr(STR_S_IN_TOTAL), tot_x, SY(146), wt_font23(), MUT_COL);
            lv_obj_t *tot = sg_lbl(s_scr, intot, tot_x + tot_cap_w, tot_y,
                                   wt_font_mono23(), INK_COL);
            wt_denom_bind(tot);
            lv_obj_update_layout(tot);
            // The unit rides the figure's own top edge rather than its
            // baseline: it is font14 beside mono23 and the pair reads as one
            // amount, the same way the hero's "sats" sits beside its number.
            if (tot_unit_w)
                sg_lbl(s_scr, wt_denom_unit(),
                       tot_x + tot_cap_w + lv_obj_get_width(tot) + SX(8), SY(146),
                       wt_font23(), MUT_COL);
        }

        // NO ADDRESS CARD, at any recipient count. This screen had TWO
        // geometries: with one recipient the send strand was left deliberately
        // unlabelled and its address went into an 82px card below the graph;
        // with several there was no card and every address rode its strand.
        // Two answers to "where does the money go", and the single case spent
        // a quarter of the screen on a box holding one line.
        //
        // One layout now: every recipient rides its own strand, the graph takes
        // the band the card held, and a row is the tap target for its own full
        // address -- which with several recipients was reachable from nowhere
        // on this screen before.
    }

    if (np) wt_help_chip(s_scr, SX(738), SY(108), WARN_COL, caution_help_cb, NULL);

    // ---- the action row --------------------------------------------------
    // HOLD TO SIGN never moves, never changes label, and never changes width.
    // Acknowledgement lives in the caution rows now, so there is no second
    // button competing for this position and no way for two taps in the same
    // place to become a signature nobody read.
    // DETAILS and BACK wear the band's word-and-arrow form, the same one
    // every other page's exits wear now; the pill boxes went with the
    // slider's. Both still stand down through s_inert while libwally works.
    s_inert[0] = wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(636),
                                 WT_ACTION_Y, SX(140), true,
                                 s_src == SRC_SD ? files_back_cb
                                                 : choose_back_cb, NULL);
    s_inert[1] = wt_arrow_action(s_scr, tr(STR_S_DETAILS), false, false,
                                 SG_DETAILS_X, WT_ACTION_Y, SX(150), false,
                                 details_open_cb, NULL);
    s_inert[2] = NULL;
#if KISS_NARROW
    // DETAILS centred between the slide's far end and BACK. At the scaled x it
    // began 5 px past the end of a 186 px track, inside its own 8 px of slop,
    // so a slide that overran by a thumb's width opened DETAILS instead of
    // signing. Centred on the lane between them, it clears each by ~50 px.
    {
        lv_obj_update_layout(s_inert[0]);
        lv_obj_update_layout(s_inert[1]);
        const int l = SG_HOLD_X + SG_HOLD_W, r = lv_obj_get_x(s_inert[0]);
        lv_obj_set_x(s_inert[1], l + (r - l - lv_obj_get_width(s_inert[1])) / 2);
    }
#endif

    // The stroke that turns the output page, watched on the screen. A graph
    // with one page ignores it, so an ordinary transaction gains no gesture.
    wt_swipe_watch(s_scr, verify_gesture_cb);

    // The slide itself, and it is THE KIT'S now -- the same 44px knob, the
    // same 8px deadband, the same 800ms pause window and the same snap past
    // 85% that every other SLIDE TO * on the device got. This screen carried
    // its own copy of the gesture for as long as the gesture existed, which is
    // why the bench's notes about the knob had to be answered twice.
    //
    // What is still this screen's is the GRAPH. It reads the travel through
    // the move hook -- one number, read twice -- so the strands run forward
    // under the finger and back when it lets go, without a second handler
    // watching the same press.
    //
    // One expression, read twice. Writing the condition out again for the test
    // seam let the seam keep reporting "inert" after the gate itself had been
    // deleted -- the self test passed against a build with no gate in it.
    const bool armed = !((np && !s_ack) || !s_recip_seen);
#ifndef ESP_PLATFORM
    s_armed = armed;
#endif
    wt_slide_t sg = {
        .txt     = sg_word(STR_S_HOLD_TO_SIGN),
        .held    = tr(STR_G_FW_KEEP_HOLDING),
        .x       = SG_HOLD_X,
        .y       = WT_ACTION_Y_SLIDE,
        .w       = SG_HOLD_W,
        .done    = sign_slide_done,
        .move    = sign_slide_move,
        // The press that acknowledged the last caution lands on the control
        // that replaced it, so the bar ignores what is LEFT of SIGN_ARM_MS
        // since that press -- not a fresh SIGN_ARM_MS. This screen rebuilds
        // itself for every state change, and a window measured from the BUILD
        // would go deaf again every time the owner came back from DETAILS.
        .deaf_ms = sign_arm_left(),
        .inert   = !armed,
    };
    lv_obj_t *bar = wt_slide(s_scr, &sg);
    s_sign_lbl = wt_slide_label(bar);
}

// ---- DETAILS: the second page for people who want the raw facts. One page,
// one tap in, one tap back — the verify screen stays simple. ----
static void details_back_cb(lv_event_t *e)
{
    (void)e;
    repaint_verify();
}

static void gloss_back_cb(lv_event_t *e)
{
    kiss_terms_leaving();
    if (s_terms_from_verify) { s_terms_from_verify = false; repaint_verify(); }
    else                     details_cb(e);
}

static void gloss_gesture_cb(lv_event_t *e)
{
    if (wt_swipe_step(e) < 0) gloss_back_cb(NULL);
}

// ---- page two, for the one term that has arithmetic behind it -------------
// THE FEE is a figure, and a figure with no working shown is a number an
// owner has to trust. Size times rate is the whole of it, and this screen is
// the only place on the device that says so.
//
// Only on THIS page. The SETTINGS reference is a reference and has no
// transaction to multiply, so its MORE never appears -- which is why the hook
// asks per term rather than the card declaring it once.
static bool sign_term_has_more(int id)
{
    return id == KISS_TERM_FEE && s_sum.est_vsize > 0 &&
           s_sum.fee_rate_x10 > 0;
}

static void glossary_cb(lv_event_t *e);
static void fee2_back_cb(lv_event_t *e) { (void)e; glossary_cb(NULL); }

static void sign_term_more(int id)
{
    if (!sign_term_has_more(id)) return;
    kiss_terms_leaving();

    lv_obj_t *parent = lv_obj_get_parent(s_scr);
    // EVERY cached child is dropped BEFORE the delete, never after.
    //
    // lv_obj_delete is synchronous and sends LV_EVENT_DELETE as it goes. The
    // slide bar's hold_press_cb answers that event, and it reaches back here
    // through hold_reset -> sign_slide_move, whose first line is
    // `if (s_graph) wt_bundle_hold(s_graph, ...)`. With the assignments after
    // the delete, s_graph is still a non NULL pointer to a child the same
    // delete has already freed, so the guard passes and the read is a use
    // after free -- ASAN, on the Turkish walk:
    //
    //   heap-use-after-free  lv_obj_get_event_count <- wt_bundle_hold
    //     <- sign_slide_move <- hold_reset <- hold_press_cb
    //     <- obj_delete_core <- lv_obj_delete <- glossary_cb
    //   freed by: obj_delete_core, the same lv_obj_delete
    //
    // Nulled first, the guard does what it was written to do. Locale
    // dependent only by accident: it needs the slide to be mid gesture when
    // the page goes, and how long the text is decides that.
    lv_obj_t *dying = s_scr;
    s_scr = NULL; s_sign_lbl = NULL;
    s_graph = NULL; s_graph_cap = NULL; s_locked = NULL;
    s_inert[0] = NULL; s_page_lbl = NULL;
    lv_obj_delete(dying);
    mk_screen(parent, tr(STR_T_FEE_CAP), NULL);
    wt_trail(s_scr, WT_ICON_WHAT, tr(STR_S_GLOSSARY_T), false);

    char vb[48], rate[48], prod[64], sats[32];
    snprintf(vb, sizeof vb, "%u %s", (unsigned)s_sum.est_vsize,
             tr(STR_T_FEE2_VB));
    // One decimal, no floats: fee_rate_x10 is sat/vB times ten because this
    // arithmetic also runs on a device with no FPU worth using.
    snprintf(rate, sizeof rate, "%llu.%u %s",
             (unsigned long long)(s_sum.fee_rate_x10 / 10),
             (unsigned)(s_sum.fee_rate_x10 % 10), tr(STR_T_FEE2_SPV));
    // SATS, whatever the owner's unit. This row is the product of the two
    // above it, size times sat/vB, and that product is sats; the figure was
    // always formatted in sats too, and it used to carry the chosen unit's
    // NAME, so with BTC chosen a 2 810 sat fee read "2 810 BTC".
    // The unit rides on the CAPTION, not after the figure: a fee as large as
    // the range allows filled the value lane, wrapped, and its unit landed
    // under the footer. The figure alone fits one line on every board.
    static char fcap[64];
    fmt_sats(s_sum.fee_sats, sats, sizeof sats);
    snprintf(prod, sizeof prod, "%s", sats);
    snprintf(fcap, sizeof fcap, "%s, sats", tr(STR_T_FEE2_C3));

    const wt_fact_t facts[3] = {
        { .cap = tr(STR_T_FEE2_C1), .val = vb,   .icon = LV_SYMBOL_FILE },
        { .cap = tr(STR_T_FEE2_C2), .val = rate, .icon = WT_ICON_QR },
        { .cap = fcap, .val = prod, .icon = LV_SYMBOL_CUT },
    };
    wt_explain(s_scr, tr(STR_T_FEE2_HEAD), tr(STR_T_FEE2_B), facts, 3);
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_BACK_X,
                    WT_ACTION_Y, SX(140), true, fee2_back_cb, NULL);
}

// Which term a caution is ASKING about. An owner who taps "high fee" wants to
// know what a fee is, and the caution flags already say which word that is --
// so the row opens on arrival rather than making them ask a second time.
//
// Only the two that map. MERGE_INS and the dust cautions are about this
// transaction's shape rather than about a word, and a link that lands on a
// term nobody asked for is worse than no link.
static int caution_term(uint16_t bits)
{
    if (bits & WPSBT_C_HIGHFEE) return KISS_TERM_FEE;
    if (bits & (WPSBT_C_SMALL_CHANGE | WPSBT_C_DUST_CHANGE |
                WPSBT_C_GAP_CHANGE)) return KISS_TERM_CHANGE;
    return -1;
}

// The term the [ ? ] lane should land on, set by a caution's own tap and
// cleared by the page reading it. -1 is the ordinary entry through the mark.
static int s_terms_land = -1;

static void caution_term_cb(lv_event_t *e)
{
    s_terms_land = (int)(intptr_t)lv_event_get_user_data(e);
    s_terms_from_verify = true;
    glossary_cb(NULL);
}

static void glossary_cb(lv_event_t *e)
{
    (void)e;
    // THREE terms, not eight, and each one opens where it stands.
    //
    // The eight were a two column reference: every definition on the glass at
    // once, at the one size that let them all fit, read start to finish to
    // find the one that mattered. Six of them were not about this screen --
    // TXID and LOCKTIME belong to the DETAILS page that already explains them
    // in place. What SIGN owes a reader is the three words on the graph in
    // front of them, and a definition list gives each one the whole lane
    // instead of an eighth of it.
    //
    // The caption is the REAL TERM. PSBT, not "the file"; the plain words are
    // the sentence underneath, and the technical name is the line under that,
    // so a reader meets the word their coordinator uses and leaves knowing
    // what it means rather than what this device decided to call it.
    lv_obj_t *parent = lv_obj_get_parent(s_scr);
    // EVERY cached child is dropped BEFORE the delete, never after.
    //
    // lv_obj_delete is synchronous and sends LV_EVENT_DELETE as it goes. The
    // slide bar's hold_press_cb answers that event, and it reaches back here
    // through hold_reset -> sign_slide_move, whose first line is
    // `if (s_graph) wt_bundle_hold(s_graph, ...)`. With the assignments after
    // the delete, s_graph is still a non NULL pointer to a child the same
    // delete has already freed, so the guard passes and the read is a use
    // after free -- ASAN, on the Turkish walk:
    //
    //   heap-use-after-free  lv_obj_get_event_count <- wt_bundle_hold
    //     <- sign_slide_move <- hold_reset <- hold_press_cb
    //     <- obj_delete_core <- lv_obj_delete <- glossary_cb
    //   freed by: obj_delete_core, the same lv_obj_delete
    //
    // Nulled first, the guard does what it was written to do. Locale
    // dependent only by accident: it needs the slide to be mid gesture when
    // the page goes, and how long the text is decides that.
    lv_obj_t *dying = s_scr;
    s_scr = NULL; s_sign_lbl = NULL;
    s_graph = NULL; s_graph_cap = NULL; s_locked = NULL;
    s_inert[0] = NULL; s_page_lbl = NULL;
    lv_obj_delete(dying);
    mk_screen(parent, tr(STR_S_GLOSSARY_T), NULL);
    // The trail names the PAGE THIS CAME FROM and nothing else. TERMS is the
    // title now, and a trail repeating it is the restatement the copy rule
    // exists to cut.
    wt_trail(s_scr, WT_ICON_WHAT, tr(STR_S_T), false);

    kiss_terms_more_hook(sign_term_has_more, sign_term_more);
    const int land = s_terms_land;
    s_terms_land = -1;
    kiss_terms_list_at(s_scr, KISS_TERMS_SIGN, 3, land);
    // The band here holds only BACK, in the right corner, so the left lane
    // is free for the one hint the plus is owed.
    kiss_terms_hint(s_scr, KISS_TERMS_SIGN, 3);

    // The stroke that opened this page closes it: a right swipe lands back
    // on the DETAILS tab it left, the same promise every deck's [ ? ] keeps.
    wt_swipe_watch(s_scr, gloss_gesture_cb);
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(592), WT_ACTION_Y, SX(160),
                    true, gloss_back_cb, NULL);
}

// Measured height of a label that was just built, so the next thing can go
// under it. LVGL sizes a wrapped label lazily; without the update the height is
// whatever it was before the text landed.
static int det_h(lv_obj_t *o)
{
    lv_obj_update_layout(o);
    return lv_obj_get_height(o);
}


static void det_term_cb(lv_event_t *e)
{
    const int which = (int)(uintptr_t)lv_event_get_user_data(e);
    static char head[64];
    static char term[64];
    static char vbuf[24];
    const char *body = NULL, *icon = NULL, *tterm = NULL, *val = NULL;
    const char *cap = NULL;
    wpsbt_details_t det;
    const bool have = (kiss_psbt_details(&det) == 0);

    switch (which) {
    case DT_LOCKTIME:
        // The SUMMARY's locktime, not the details struct's. Both are read from
        // the same transaction in the same pass, but this card is opened from
        // the verify screen too -- by the badge on its title line -- and
        // kiss_psbt_details may refuse, which drew "locktime 0: can confirm any
        // time" under a badge naming the block it cannot confirm before. One
        // fact, one source.
        // A locktime every input switches off is no lock, and the card says
        // so rather than naming a block the payment does not wait for.
        body = wt_split_colon(!s_sum.locktime ? tr(STR_S_D_LT_ZERO)
                              : !s_sum.lock_binds ? tr(STR_S_D_LT_OFF)
                              : wpsbt_lock_is_time(s_sum.locktime)
                                  ? tr(STR_S_D_LT_TIME)
                                  : tr(STR_S_D_LT_NONZERO),
                              head, sizeof head);
        // A relative lock (BIP68) on any input, counted over every input. With
        // no locktime the line above says it "can confirm any time", which an
        // input asking for a coin age makes untrue, so that line gives way.
        if (s_sum.n_rel_lock) {
            static char rbody[320];
            char ra[48], rs[224];
            rel_max_str(ra, sizeof ra);
            snprintf(rs, sizeof rs, tr(STR_S_D_RLOCK_FMT),
                     (unsigned)s_sum.n_rel_lock, ra);
            if (s_sum.locktime)
                snprintf(rbody, sizeof rbody, "%s\n%s", body, rs);
            else
                snprintf(rbody, sizeof rbody, "%s", rs);
            body = rbody;
        }
        icon = WT_ICON_LOCK;
        // ...and WHICH block, framed, plus the phrase the badge no longer has
        // room for. Without it the card was a title over one line of grey and
        // 250px of nothing -- the VOID shape -- opened from a badge whose whole
        // content is a number the card then never mentioned.
        if (s_sum.lock_binds) {
            lock_when_str(vbuf, sizeof vbuf, true);
            cap = tr(wpsbt_lock_is_time(s_sum.locktime) ? STR_S_D_LT_TIME_CAP
                                                        : STR_S_D_LT_CAP);
            val = vbuf;
        }
        break;
    case DT_TXID:
        // The note that used to sit under the id, in the column. It is an
        // explanation, and this page keeps its explanations behind a "?" --
        // the id is the fact, whether it survives signing is the lesson.
        body = det.txid_final ? tr(STR_S_D_TXID_SAME) : tr(STR_S_D_TXID_CHANGES);
        snprintf(head, sizeof head, "%s", tr(STR_S_D_TXID));
        // ...and the word an owner meets in their coordinator, on the
        // TECHNICAL line every other definition here already carries. This
        // card was the one without it, which is what made it a title and a
        // paragraph of grey. It costs no key: the glossary's fourth line IS
        // "TXID: the tracking ID after it is sent", and wt_split_colon takes
        // the term off the front of it in whatever locale is rendering --
        // the same lift the FEE RATE case below already makes.
        gloss_line(3, term, sizeof term);
        tterm = term;
        icon = GLOSS_ICONS[3];
        // ...and the ID ITSELF, framed, because the row that carries it is
        // behind this overlay and the card was otherwise a title over four
        // lines of grey -- "this explainer page looks plain", from the bench,
        // about this exact screen. Head and tail with the middle elided, the
        // same way every long hex value on this device is shown.
        if (have && det.txid[0]) {
            snprintf(vbuf, sizeof vbuf, "%.8s\xE2\x80\xA6%.8s",
                     det.txid, det.txid + 56);
            val = vbuf;
        }
        break;
    case DT_SIGHASH:
        body = wt_split_colon(tr(STR_S_D_SIGHASH), head, sizeof head);
        icon = LV_SYMBOL_OK;
        // ...and what that BUYS the reader, framed, because the card was a
        // title over two lines of grey and 250px of nothing -- the shape the
        // VOID check was written to find, on the least known term the strip
        // carries. The body says what the signature covers; this says what
        // covering it prevents, which is the part an owner is here for and
        // the one thing the sentence never got to.
        cap = tr(STR_S_D_SH_CAP);
        val = tr(STR_S_D_SH_VAL);
        break;
    case DT_RBF:
        body = wt_split_colon(s_sum.rbf ? tr(STR_S_D_RBF_ON)
                                        : tr(STR_S_D_RBF_OFF),
                              head, sizeof head);
        icon = s_sum.rbf ? WT_ICON_REPLACE : WT_ICON_LOCK;
        break;
    default:
        body = gloss_line(4, head, sizeof head);      // FEE RATE
        icon = LV_SYMBOL_CUT;
        break;
    }
    wt_explain_t x = {
        .title      = head,
        .icon       = icon,
        .cap        = cap,
        .val        = val,
        .body       = body ? body : "",
        .term       = tterm,
        .term_label = tterm ? tr(STR_G_TECHNICAL) : NULL,
        .ok_txt     = tr(STR_C_OK),
    };
    wt_explain_open(s_scr, &x);
}


// ---- DETAILS: a deck now, one subject per tab ------------------------------
// The one-page form put two crammed columns and seven font14 facts on one
// screen and the bench called it overwhelming. The device's own deck carries
// it instead -- INPUTS, OUTPUTS, TRANSACTION -- each tab the full lane at
// the sizes the rest of the device reads at, the round [ ? ] in the corner
// opening SIMPLE EXPLAINERS where the pill box used to, and the stroke
// reaching it past the last tab exactly as on SETTINGS, KEYS and RECEIVE.
static wt_pane_t s_dctx;
static wpsbt_details_t s_det;     // fetched on entry; the tabs read from it

static void details_tab_build(void);

static void details_tab_cb(lv_event_t *e)
{
    wt_pane_go(&s_dctx, (int)(intptr_t)lv_event_get_user_data(e), false,
               details_tab_build);
}

static void details_gesture_cb(lv_event_t *e)
{
    const int step = wt_swipe_step(e);
    if (!step) return;
    const int to = s_dctx.tab + step;
    if (to > 2) { glossary_cb(NULL); return; }  // past the end: the explainers
    if (to < 0) return;
    wt_pane_go(&s_dctx, to, false, details_tab_build);
}

// Where each tab's content starts. The 3.5in starts it at 72, 14 px under the
// tab words rather than 20: the TRANSACTION tab needs those 6 px to fit its
// four rows above the floor, and the other two start with it so a heading
// does not jump when the tab changes.
#define DT_TOP (KISS_NARROW ? 72 : SY(118))

// A marked metadata line: the mark in its own label because the mono faces
// carry no icon plane -- one label in mono18 would draw the glyph as the
// missing-fallback box.
// Returns the LINE, so a caller can close a group with a pad on the last one.
static lv_obj_t *dtab_meta(lv_obj_t *row, const char *icon, const char *txt,
                           lv_color_t col)
{
    lv_obj_t *ln = lv_obj_create(row);
    lv_obj_remove_style_all(ln);
    lv_obj_set_size(ln, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(ln, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(ln, SX(10), 0);
    lv_obj_t *ic = lv_label_create(ln);
    lv_label_set_text(ic, icon);
    lv_obj_set_style_text_font(ic, wt_font14(), 0);
    lv_obj_set_style_text_color(ic, col, 0);
    lv_obj_t *l = lv_label_create(ln);
    lv_label_set_text(l, txt);
    // Guarded: a silent payment input's line carries the translated badge.
    lv_obj_set_style_text_font(l, wt_chrome18(txt), 0);
    lv_obj_set_style_text_color(l, col, 0);
    return ln;
}

// INPUTS: what this transaction spends. The amount leads at 28 with its
// proven/claimed mark, the coin it came from and the key that owns it under
// it at mono18 -- all up from the font14 the two-column page forced.
static void dtab_inputs(lv_obj_t *p)
{
    char buf[256], a[32];
    if (s_det.n_total > s_det.n_in)          // more than the struct can hold
        snprintf(buf, sizeof buf, tr(STR_S_D_MANYIN_FMT),
                 (unsigned)s_det.n_total, (unsigned)s_det.n_in);
    else
        snprintf(buf, sizeof buf, tr(STR_S_D_INPUTS_FMT),
                 (unsigned)s_det.n_in);
    lv_obj_t *h = wt_section(p, buf, SX(24), DT_TOP);
    lv_obj_set_width(h, SX(728));
    lv_label_set_long_mode(h, LV_LABEL_LONG_WRAP);
    const int ly = DT_TOP + det_h(h) + SY(10);

    lv_obj_t *il = lv_obj_create(p);
    lv_obj_remove_style_all(il);
    lv_obj_set_pos(il, SX(24), ly);
    lv_obj_set_size(il, SX(752), WT_CONTENT_BOTTOM - SY(6) - ly);
    lv_obj_set_style_pad_row(il, SY(4), 0);
    lv_obj_set_flex_flow(il, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(il, LV_DIR_VER);
    // MODE_ON once anything is below the fold: a list with more must not
    // look identical to one that ends here.
    lv_obj_set_scrollbar_mode(il, s_det.n_in > 3 ? LV_SCROLLBAR_MODE_ON
                                                 : LV_SCROLLBAR_MODE_AUTO);
    wt_list_scrollbar(il);
    lv_obj_set_style_bg_opa(il, LV_OPA_TRANSP, 0);
    // NO PER INPUT CONTAINER. `il` is already a flex COLUMN, so wrapping each
    // input's three lines in a second column bought exactly one thing: a 14px
    // bottom pad. That is sixteen objects on this page spent on a gap, and
    // this page has none to spare -- the LVGL heap peaks at 87% with 57%
    // fragmentation, and sixteen MORE objects here do not fail, they hand
    // lv_obj_create a NULL parent or spin lv_refr_now at 100% forever.
    //
    // The pad goes on the last line of each group instead, which is what it
    // always meant. The lines are unchanged: a mark label and a text label in
    // a flex row, because the mark has to be a separate label to stay MONO
    // text beside it -- only the lat faces carry the FontAwesome plane
    // (tools/fonts/gen_fonts.sh), so one merged label would put a txid and a
    // derivation path into a proportional face.
    for (uint32_t i = 0; i < s_det.n_in; i++) {
        lv_obj_t *row = il;

        wt_fmt_amount(s_det.ins[i].sats, a, sizeof a);
        // The verify screen can only say "one of these amounts is not
        // proven". This is the page that says WHICH: a tick when a previous
        // transaction hashing to this outpoint vouched for the amount, an
        // eye-slash in WARN when it is only what the coordinator claimed.
        bool ok = s_det.ins[i].proven;
        snprintf(buf, sizeof buf, "%s %s %s",
                 ok ? LV_SYMBOL_OK : WT_ICON_HIDDEN, a, wt_denom_unit());
        lv_obj_t *amt = lv_label_create(row);
        lv_label_set_text(amt, buf);
        lv_obj_set_style_text_color(amt, ok ? INK_COL : wt_ink_for(WARN_COL), 0);
        lv_obj_set_style_text_font(amt, wt_font28(), 0);
        wt_denom_bind(amt);

        // The coin being spent -- first 8 + last 8 of its txid and the
        // output index -- and the key that owns it, each behind the
        // glossary's own mark so the line says what it is without a label.
        snprintf(buf, sizeof buf, "%.8s...%s : %u",
                 s_det.ins[i].txid, s_det.ins[i].txid + 56,
                 (unsigned)s_det.ins[i].vout);
        // ...and the coin age this input asks for, when it asks for one, on
        // the same line: this page has no objects to spare for a new one.
        if (s_det.ins[i].rel_kind != WPSBT_REL_NONE) {
            char ra[32], rl[48];
            rel_age_str(s_det.ins[i].rel_kind, s_det.ins[i].rel_age, ra, sizeof ra);
            snprintf(rl, sizeof rl, tr(STR_S_RLOCK_BADGE_FMT), ra);
            snprintf(buf + strlen(buf), sizeof buf - strlen(buf), "   %s", rl);
        }
        dtab_meta(row, GLOSS_ICONS[3], buf, MUT_COL);

        // BIP376 received-SP input: its key is spend+tweak, not a BIP84
        // child, so the silent-payment badge stands in for a misleading
        // BIP32 path.
        // Another signer's input in a shared send: no path of ours exists
        // for it, and printing zeroed fields as one would invent a key.
        if (s_det.ins[i].foreign)
            snprintf(buf, sizeof buf, "%s", tr(STR_S_D_FOREIGN_IN));
        else if (s_det.ins[i].is_sp)
            snprintf(buf, sizeof buf, "m/352'/%d'/0'   %s",
                     s_sum.testnet ? 1 : 0, tr(STR_S_SP_BADGE));
        else
            snprintf(buf, sizeof buf, "m/%u'/%d'/0'/%u/%u",
                     (unsigned)s_det.ins[i].purpose, s_sum.testnet ? 1 : 0,
                     (unsigned)s_det.ins[i].change,
                     (unsigned)s_det.ins[i].index);
        // The group's gap, on its last line: what the container carried.
        lv_obj_set_style_pad_bottom(dtab_meta(row, GLOSS_ICONS[6], buf, OK_COL),
                                    SY(14), 0);
    }
}

// OUTPUTS: where it goes. Every destination readable without a gate: the
// amount at 28 with the change mark and index, the fold at mono28 -- the
// same face every other address on the device compares in -- and the row
// still OPENS the whole address, so the fold stays a summary with the full
// form behind it rather than a truncation with nothing behind it.
static void dtab_outputs(lv_obj_t *p)
{
    char buf[256], a[32];
    uint32_t n_ours = 0;
    for (int i = 0; i < (int)s_sum.n_out && i < WPSBT_MAX_OUTS; i++)
        if (s_sum.outs[i].is_change) n_ours++;
    snprintf(buf, sizeof buf, tr(STR_S_D_OUTPUTS_FMT),
             (unsigned)s_sum.n_out, (unsigned)n_ours);
    lv_obj_t *h = wt_section(p, buf, SX(24), DT_TOP);
    lv_obj_set_width(h, SX(728));
    lv_label_set_long_mode(h, LV_LABEL_LONG_WRAP);
    const int oy = DT_TOP + det_h(h) + SY(10);

    lv_obj_t *ol = lv_obj_create(p);
    lv_obj_remove_style_all(ol);
    lv_obj_set_pos(ol, SX(24), oy);
    lv_obj_set_size(ol, SX(752), WT_CONTENT_BOTTOM - SY(6) - oy);
    lv_obj_set_style_pad_row(ol, SY(4), 0);
    lv_obj_set_flex_flow(ol, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(ol, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(ol, s_sum.n_out > 2 ? LV_SCROLLBAR_MODE_ON
                                                  : LV_SCROLLBAR_MODE_AUTO);
    wt_list_scrollbar(ol);
    lv_obj_set_style_bg_opa(ol, LV_OPA_TRANSP, 0);
    for (int i = 0; i < (int)s_sum.n_out && i < WPSBT_MAX_OUTS; i++) {
        lv_obj_t *row = lv_obj_create(ol);
        lv_obj_remove_style_all(row);
        lv_obj_set_width(row, lv_pct(100));
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_bottom(row, SY(14), 0);

        wt_fmt_amount(s_sum.outs[i].sats, a, sizeof a);
        // The change mark is the output's own claim -- re-derived and
        // verified on this device -- and green because that is a status. A
        // recipient gets no mark: the signer has nothing to vouch for about
        // someone else's address.
        const bool ours = s_sum.outs[i].is_change;
        if (ours) snprintf(buf, sizeof buf, "%s %s %s  #%u", GLOSS_ICONS[2],
                           a, wt_denom_unit(), (unsigned)s_sum.outs[i].index);
        else      snprintf(buf, sizeof buf, "%s %s", a, wt_denom_unit());
        lv_obj_t *amt = lv_label_create(row);
        lv_label_set_text(amt, buf);
        lv_obj_set_style_text_color(amt, ours ? OK_COL : INK_COL, 0);
        lv_obj_set_style_text_font(amt, wt_font28(), 0);
        wt_denom_bind(amt);

        lv_obj_t *ao = wt_addr_short(row, s_sum.outs[i].addr,
                                     wt_font_mono28());
        lv_obj_add_flag(ao, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(ao, 8);
        lv_obj_add_event_cb(ao, addr_tap_cb, LV_EVENT_CLICKED,
                            (void *)s_sum.outs[i].addr);
        // A silent payment output's on-chain address is not the one handed
        // over -- said beside the very address it is about.
        if (s_sum.outs[i].is_sp) {
            lv_obj_t *spn = lv_label_create(row);
            lv_label_set_text(spn, sp_onchain_note());
            lv_obj_set_style_text_color(spn, MUT_COL, 0);
            lv_obj_set_width(spn, SX(728));
            lv_obj_set_style_text_font(spn,
                wt_body_font(sp_onchain_note(), SX(728), SY(200)), 0);
            lv_label_set_long_mode(spn, LV_LABEL_LONG_WRAP);
        }
    }
}

// One TRANSACTION flag row: the accent mark, the fact beside it in ink at
// 23, its own "?" at the lane's edge. Advances *y.
static void dtab_flag_row(lv_obj_t *p, int *y, int pitch, const char *icon,
                          const char *head, int term)
{
    // SY(3): the unscaled 3 dropped the 3.5in's 14 px marks below their words.
    lv_obj_t *ic = wt_lbl(p, icon, SX(24), *y + SY(3), wt_font23(), wt_accent());
    lv_obj_add_flag(ic, WT_FLAG_ACCENT);
    lv_obj_t *h = wt_lbl(p, head, SX(64), *y, wt_font23(), INK_COL);
    lv_obj_set_width(h, SX(728) - SX(40) - SX(40));
    lv_obj_set_height(h, lv_font_get_line_height(wt_font23()));
    lv_label_set_long_mode(h, LV_LABEL_LONG_DOT);
#if KISS_NARROW
    // Four 26 px rings stacked at a pitch of 28 on the 3.5in, centred on their
    // lines. A ring's usual 12 px of reach would lie over the ring below it,
    // and LVGL hands a shared point to the object made last, so the lower half
    // of every "?" opened the next row's card. Each ring reaches half the gap
    // and no further, and the WHOLE LINE takes the tap instead: the words
    // reach half the pitch up and down, so the four lines tile the column
    // with nothing shared and a thumb has the row, not a 26 px circle, to hit.
    const int flh = lv_font_get_line_height(wt_font23());
    lv_obj_add_flag(h, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(h, (pitch - flh) / 2);
    lv_obj_add_event_cb(h, det_term_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)term);
    lv_obj_t *chip = wt_help_chip(p, SX(24) + SX(728) - SX(26),
                                  *y + WT_HELP_CHIP_GROW + (flh - WT_HELP_CHIP_D) / 2,
                                  MUT_COL, det_term_cb, (void *)(uintptr_t)term);
    lv_obj_set_ext_click_area(chip, (pitch - WT_HELP_CHIP_D) / 2);
#else
    wt_help_chip(p, SX(24) + SX(728) - SX(26), *y - 2, MUT_COL, det_term_cb,
                 (void *)(uintptr_t)term);
#endif
    *y += pitch;
}

// TRANSACTION: the id to find it by, the total in the other unit, and the
// four normalcy facts, each with its own "?" -- a whole lane each, where
// the old right column gave all seven of them 252px of font14.
static void dtab_tx(lv_obj_t *p)
{
    char buf[256], gt[96];
    int ry = DT_TOP;
    lv_obj_t *sec = wt_section(p, tr(STR_S_D_TXID), SX(24), ry);
#if KISS_NARROW
    // The ring's top on the heading's, not 4 px above it: grown about the
    // scaled chip it rose into the tab strip's lane.
    wt_help_chip(p, SX(24) + SX(728) - SX(26), ry - 2 + WT_HELP_CHIP_GROW, MUT_COL,
                 det_term_cb, (void *)(uintptr_t)DT_TXID);
    // Under the heading's MEASURED box on the 3.5in. The scaled 16 is less
    // than the heading's own 17, so TRANSACTION ID sat a pixel into the id.
    // The 3.5in's gaps in this column are no box at all: each face's own
    // leading already leaves 8 to 10 px between the blocks' glyphs, and every
    // pixel saved here goes to the pitch of the four "?" rows below.
    ry += det_h(sec);
#else
    wt_help_chip(p, SX(24) + SX(728) - SX(26), ry - 2, MUT_COL, det_term_cb,
                 (void *)(uintptr_t)DT_TXID);
    (void)sec;
    ry += SY(24);
#endif
    group4(s_det.txid, gt, sizeof gt);
    lv_obj_t *tx = wt_lbl(p, gt, SX(24), ry, wt_font_mono18(), INK_COL);
    lv_obj_set_width(tx, SX(728) - SX(34));
    lv_label_set_long_mode(tx, LV_LABEL_LONG_WRAP);
    ry += det_h(tx) + (KISS_NARROW ? 0 : 8);

    // The same total in the other unit, at 28 and in ink: it is the number a
    // holder reads off the glass and compares against the coordinator, which
    // is the entire reason it is here.
    wt_fmt_amount_alt(hero_sats(), gt, sizeof gt);
    snprintf(buf, sizeof buf, "= %s %s", gt, wt_denom_unit_alt());
    lv_obj_t *bt = wt_lbl(p, buf, SX(24), ry, wt_font28(), INK_COL);
    wt_denom_bind(bt);
    ry += det_h(bt) + (KISS_NARROW ? 0 : 10);

    // The flag rows: each head is the whole fact (wt_split_colon reads the
    // head:tail shape the locales already write; the tail lives on the "?"
    // card), and the version and locktime numbers ride one head.
    char sh_head[64], rbf_head[64];
    snprintf(buf, sizeof buf, tr(STR_S_D_VER_LT_FMT),
             (unsigned)s_det.version, (unsigned)s_det.locktime);
    wt_split_colon(tr(STR_S_D_SIGHASH), sh_head, sizeof sh_head);
    wt_split_colon(s_sum.rbf ? tr(STR_S_D_RBF_ON) : tr(STR_S_D_RBF_OFF),
                   rbf_head, sizeof rbf_head);
    uint64_t pct10 = s_sum.send_sats
                   ? (uint64_t)s_sum.fee_sats * 1000ull / s_sum.send_sats : 0;
    char fee_line[256];
    if (s_sum.send_sats)
        snprintf(fee_line, sizeof fee_line, tr(STR_S_FEERATE_PCT_FMT),
                 (unsigned long long)(s_sum.fee_rate_x10 / 10),
                 (unsigned)(s_sum.fee_rate_x10 % 10),
                 (unsigned long long)(pct10 / 10),
                 (unsigned long long)(pct10 % 10));
    else
        snprintf(fee_line, sizeof fee_line, tr(STR_S_FEERATE_FMT),
                 (unsigned long long)(s_sum.fee_rate_x10 / 10),
                 (unsigned)(s_sum.fee_rate_x10 % 10));

    const int flh = lv_font_get_line_height(wt_font23());
    int pitch = flh + 8;
#if KISS_NARROW
    // The four rows share what is left above the floor. At the scaled pitch
    // the last one and its "?" ran 12 px past it; the pitch gives before the
    // type does, and never below 2 px between one "?" ring and the next --
    // the rings are centred on their lines, so the last one's foot is 4 px
    // under its words and that is what has to clear the floor.
    {
        const int foot = (WT_HELP_CHIP_D - flh) / 2;
        const int fit = (WT_CONTENT_BOTTOM - ry - flh - foot) / 3;
        if (fit < pitch) pitch = fit;
        if (pitch < WT_HELP_CHIP_D + 2) pitch = WT_HELP_CHIP_D + 2;
    }
#endif
    dtab_flag_row(p, &ry, pitch, LV_SYMBOL_CUT, fee_line, DT_FEE);
    dtab_flag_row(p, &ry, pitch, WT_ICON_LOCK, buf, DT_LOCKTIME);
    dtab_flag_row(p, &ry, pitch, LV_SYMBOL_OK, sh_head, DT_SIGHASH);
    // The same mark the RBF explainer wears, so the row and the card that
    // explains it are recognisably about one thing.
    dtab_flag_row(p, &ry, pitch, s_sum.rbf ? WT_ICON_REPLACE : WT_ICON_LOCK,
                  rbf_head, DT_RBF);
}

static void details_tab_build(void)
{
    lv_obj_t *p = s_dctx.pane;
    switch (s_dctx.tab) {
    case 0:  dtab_inputs(p);  break;
    case 1:  dtab_outputs(p); break;
    default: dtab_tx(p);      break;
    }
}

static void details_cb(lv_event_t *e)
{
    (void)e;
    wt_denom_on_tap(denom_tap_details);   // a figure tapped here rebuilds here
    if (kiss_psbt_details(&s_det) != 0)
        return;
    lv_obj_delete_async(s_scr); s_scr = NULL; s_sign_lbl = NULL;
    s_graph = NULL; s_graph_cap = NULL; s_locked = NULL;
    s_inert[0] = NULL; s_page_lbl = NULL;
    // No subtitle: the tab strip owns that band now, and the file name is on
    // the verify screen this deck was opened from and returns to.
    mk_screen(s_parent, tr(STR_S_DETAILS), NULL);

    wt_tab_t t[3] = {
        { .icon = LV_SYMBOL_DOWNLOAD, .label = tr(STR_S_D_TAB_INS)  },
        { .icon = LV_SYMBOL_UPLOAD,   .label = tr(STR_S_D_TAB_OUTS) },
        { .icon = LV_SYMBOL_LIST,     .label = tr(STR_S_D_TAB_TX)   },
    };
    s_dctx.scr    = s_scr;
    s_dctx.select = wt_tabs_flex_select;
    s_dctx.tabs   = wt_tabs_flex(s_scr, t, 3, s_dctx.tab, details_tab_cb);
    wt_pane_tabs_watch(&s_dctx);
    wt_swipe_watch(s_scr, details_gesture_cb);
    // The corner [ ? ] is the way into SIMPLE EXPLAINERS now -- the pill box
    // it replaces was the last box on the page. The stroke past TRANSACTION
    // lands there too, and the glossary's own right stroke comes back.
    wt_help_tab_n(s_scr, NULL, kiss_terms_unread(KISS_TERMS_SIGN, 3),
                  glossary_cb, NULL);

    s_dctx.pane = wt_pane_new(&s_dctx);
    details_tab_build();

    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(592), WT_ACTION_Y, SX(160),
                    true, details_back_cb, NULL);
}

// Fresh entry from the verify band lands on INPUTS; the context keeps its
// tab across the rebuild a figure tap or a glossary BACK causes, which is
// what returns a reader to the tab they left.
static void details_open_cb(lv_event_t *e)
{
    s_dctx.tab = 0;
    details_cb(e);
}

// ---- QR out: the signed PSBT as an animated QR (UR, or pMofN if it came
// that way). Static-in still leaves as animated UR — a signed PSBT rarely
// fits one readable QR at 288px, and every coordinator that speaks QR reads UR.
// Uppercase UR text fits more data in QR alphanumeric mode. Keep the familiar
// multipart grids instead of choosing the smallest possible matrix: changing
// the grid also changes integer module scale, centering and white margin.
// The 206px narrow canvas keeps 4px normal / 5px easy modules (versions 8/6).
// Wide cards keep versions 13/9. Only replies already filling these grids use
// larger fragments; small replies retain their existing binary geometry.
// Fragment sizes leave room for late sequence numbers at the signed-PSBT
// ceiling; pMofN stays on the binary renderer.
#if KISS_NARROW
#define QR_OUT_UR_FRAG       60
#define QR_OUT_UR_FRAG_EZ    30
#define QR_OUT_UR_LEGACY     42
#define QR_OUT_UR_LEGACY_EZ  20
#define QR_OUT_UR_VERSION     8
#define QR_OUT_UR_VERSION_EZ  6
#else
#define QR_OUT_UR_FRAG      180
#define QR_OUT_UR_FRAG_EZ    90
#define QR_OUT_UR_LEGACY    120
#define QR_OUT_UR_LEGACY_EZ  60
#define QR_OUT_UR_VERSION    13
#define QR_OUT_UR_VERSION_EZ  9
#endif

static void qr_tick(lv_timer_t *t)
{
    (void)t;
    char part[600];
    if (!s_qenc || qrt_encoder_next(s_qenc, part, sizeof part) != 0) return;
    int n = qrt_encoder_parts(s_qenc);
    if (s_qr_img) {
        lv_result_t rc = !s_qr_ur_text
            ? wt_qr_update(s_qr_img, part, (uint32_t)strlen(part))
            : wt_qr_update_ur(s_qr_img, part, (uint32_t)strlen(part),
                             s_qr_ez ? QR_OUT_UR_VERSION_EZ : QR_OUT_UR_VERSION,
                             n == 1);
        if (rc != LV_RESULT_OK) return;  // keep the counter on the visible frame
    }
    if (s_part_lbl && n > 1) {
        s_part_i = s_part_i % n + 1;
        char b[64];
        snprintf(b, sizeof b, tr(STR_S_QR_PART_FMT), s_part_i, n);
        lv_label_set_text(s_part_lbl, b);
    }
}

// Easy scan halves the data per frame, uses the larger-module grid and slows
// the loop to 600ms. The transport defaults remain available to other callers.
static int qr_enc_start(void)
{
    int fmt = (s_qr_fmt == QRT_FMT_PMOFN) ? QRT_FMT_PMOFN : QRT_FMT_UR;
    // The code carries the trimmed copy (kiss_psbt_export_copy); s_out keeps
    // the whole signed PSBT for the card, the fingerprint and a retry. The
    // encoder copies what it is given, so the trimmed bytes only live here.
    // Any failure to trim sends the full PSBT, which is what this always did.
    const uint8_t *src = s_out;
    size_t n = s_out_len;
    uint8_t *trim = malloc(s_out_len);
    size_t tl = 0;
    if (trim && kiss_psbt_export_copy(s_out, s_out_len, trim, s_out_len, &tl) == 0) {
        src = trim;
        n = tl;
    }
    qrt_encoder_t *ne = NULL;
    bool use_text = false;
    if (fmt == QRT_FMT_UR) {
        // cUR balances fragments, so a short multipart reply may have used a
        // smaller grid than the profile ceiling. Probe its actual old frame
        // instead of forcing every reply into that ceiling. Recreate after
        // probing so part one is still the first frame presented to a camera.
        const int legacy = s_qr_ez ? QR_OUT_UR_LEGACY_EZ : QR_OUT_UR_LEGACY;
        const int version = s_qr_ez ? QR_OUT_UR_VERSION_EZ : QR_OUT_UR_VERSION;
        qrt_encoder_t *probe = qrt_encoder_new_frag(fmt, src, n, legacy);
        if (probe) {
            char first[600];
            bool ready = qrt_encoder_next(probe, first, sizeof first) == 0;
            if (ready)
                use_text = wt_qr_binary_version((uint32_t)strlen(first)) == version;
            qrt_encoder_free(probe);
            if (ready) {
                const int frag = use_text ? (s_qr_ez ? QR_OUT_UR_FRAG_EZ : QR_OUT_UR_FRAG)
                                          : legacy;
                ne = qrt_encoder_new_frag(fmt, src, n, frag);
            }
        }
    } else {
        ne = qrt_encoder_new_frag(fmt, src, n, s_qr_ez ? 50 : 0);
    }
    if (trim) {
        kiss_wipe(trim, s_out_len);
        free(trim);
    }
    if (!ne) return -1;
    if (s_qenc) qrt_encoder_free(s_qenc);
    s_qenc = ne;
    s_qr_ur_text = use_text;
    return 0;
}

// The toggle's state is the MARK: the tick sits in the layout at all times
// (opa 0 when off) so the word never shifts under the finger -- a control
// that moves between visits is the thing the duress screens already banned.
// The knob's travel is the track less its two pads, and the two colours are
// the whole of the state. WT_FLAG_ACCENT_FILL rather than WT_FLAG_ACCENT: the
// knob IS the mark rather than something with ink on it, so a theme change has
// to repaint its fill or the switch stays on in last theme's colour.
#define EZ_TRACK_W  SX(44)
#define EZ_TRACK_H  SY(24)
#define EZ_KNOB_D   SX(18)
#define EZ_KNOB_PAD ((EZ_TRACK_H - EZ_KNOB_D) / 2)

static void ez_sync(void)
{
    if (s_ez_word) {
        lv_obj_set_style_text_color(s_ez_word, s_qr_ez ? wt_accent() : INK_COL, 0);
        if (s_qr_ez) lv_obj_add_flag(s_ez_word, WT_FLAG_ACCENT);
        else         lv_obj_remove_flag(s_ez_word, WT_FLAG_ACCENT);
    }
    if (!s_ez_knob) return;
    lv_obj_set_x(s_ez_knob, s_qr_ez ? EZ_TRACK_W - EZ_KNOB_PAD - EZ_KNOB_D
                                    : EZ_KNOB_PAD);
    lv_obj_set_style_bg_color(s_ez_knob, s_qr_ez ? wt_accent() : WT_MUT, 0);
    if (s_qr_ez) lv_obj_add_flag(s_ez_knob, WT_FLAG_ACCENT_FILL);
    else         lv_obj_remove_flag(s_ez_knob, WT_FLAG_ACCENT_FILL);
}

static void qr_ez_cb(lv_event_t *e)
{
    (void)e;
    s_qr_ez = !s_qr_ez;
    if (qr_enc_start() != 0) { s_qr_ez = !s_qr_ez; return; }  // old QR keeps playing
    ez_sync();
    if (s_qr_tmr) { lv_timer_delete(s_qr_tmr); s_qr_tmr = NULL; }
    int n = qrt_encoder_parts(s_qenc);
    if (n > 1)
        s_qr_tmr = lv_timer_create(qr_tick, s_qr_ez ? 600 : 250, NULL);
    else if (s_part_lbl)
        lv_label_set_text(s_part_lbl, tr(STR_S_QR_SINGLE));
    s_part_i = 0;
    qr_tick(NULL);
}

static void qr_out_screen(size_t sw, bool rebuild)
{
    lv_obj_t *parent = lv_obj_get_parent(s_scr);
    // EVERY cached child is dropped BEFORE the delete, never after.
    //
    // lv_obj_delete is synchronous and sends LV_EVENT_DELETE as it goes. The
    // slide bar's hold_press_cb answers that event, and it reaches back here
    // through hold_reset -> sign_slide_move, whose first line is
    // `if (s_graph) wt_bundle_hold(s_graph, ...)`. With the assignments after
    // the delete, s_graph is still a non NULL pointer to a child the same
    // delete has already freed, so the guard passes and the read is a use
    // after free -- ASAN, on the Turkish walk:
    //
    //   heap-use-after-free  lv_obj_get_event_count <- wt_bundle_hold
    //     <- sign_slide_move <- hold_reset <- hold_press_cb
    //     <- obj_delete_core <- lv_obj_delete <- glossary_cb
    //   freed by: obj_delete_core, the same lv_obj_delete
    //
    // Nulled first, the guard does what it was written to do. Locale
    // dependent only by accident: it needs the slide to be mid gesture when
    // the page goes, and how long the text is decides that.
    lv_obj_t *dying = s_scr;
    s_scr = NULL; s_sign_lbl = NULL;
    s_graph = NULL; s_graph_cap = NULL; s_locked = NULL;
    s_inert[0] = NULL; s_page_lbl = NULL;
    lv_obj_delete(dying);

    // EASY SCAN survives the round trip through the signature panel. It did
    // not: this reset ran on every build of the screen, and the only other
    // caller is the BACK out of the "?" -- so an owner whose phone could not
    // catch the loop turned the control on, opened the explainer to find out
    // what the code was for, came back, and the control was off again with
    // nothing on the glass saying why or that anything had happened.
    //
    // The part COUNTER still starts over, and that is not the same bug: the
    // encoder is rebuilt here, so the next frame really is part one. A counter
    // carried across a fresh encoder would print a number the square on screen
    // does not match, on the page a transaction leaves by.
    if (!rebuild) s_qr_ez = false;
    s_out_len = sw;
    if (qr_enc_start() != 0) {
        // The encoder is the last step of the QR route and the signature is
        // already made, so this is the same state a failed card write leaves:
        // held, not lost. It used to be a hand-built dead end whose BACK was
        // close_cb -- the one exit in the flow that unmounted the card and
        // dropped the owner home, throwing the signature away on the way.
        held_screen(parent, tr(STR_S_QR_FAIL_ENC), true);
        return;
    }

#if KISS_NARROW
    // No subtitle on the 3.5in: its line is the band's here (see the foot of
    // this function), because the code needs the rows it stood on.
    mk_screen(parent, sg_word(STR_S_SIGNED_T), NULL);
#else
    mk_screen(parent, sg_word(STR_S_SIGNED_T), sg_word(STR_S_QR_SUB));
#endif
    // The tick, without the padlock pair the SD screen carries -- see
    // signed_title_row for why this page leaves it off.
    signed_title_row();
    // 302/274, down from 316/288 at y=100. The old card ran to y=415 and the
    // QR bitmap itself to 401, so its bottom 4px sat in the action band and is
    // now painted over by the bar: a signed transaction that will not scan.
    // The card shrinks rather than the quiet zone, so the 14px of white around
    // the code is exactly what it was and only the modules are 5% smaller.
    // _bare: the kit's "+" cue hangs 36px off the LEFT of the card, which on a
    // card at the page margin puts it 6px from the edge of the panel. The card
    // is the control -- it has been tappable since the zoom existed -- and a
    // cue pinned outside the lane was the page pointing at a second one. The
    // square itself is the affordance here; the sub line says to scan it.
#if KISS_NARROW
    // THE FULL HEIGHT on the 3.5in, from under the title to 2 px over the
    // floor. Scaled to 181 px under the subtitle, the code was 164: 2 px a dot
    // for a default frame and 3 for EASY SCAN, which a phone reads as grey.
    // 206 px is 4 a dot for the default frame and 5 for EASY SCAN at the
    // fragment sizes qr_enc_start picks for this board, with 10 and 5 px of
    // white round them. The subtitle's rows were the price, so its sentence
    // moved to the band. The card still ends left of x=240, where the arrival
    // motion's dismissing press lands.
    wt_qr_card_bare(s_scr, &s_qr_img, 18, 36, 216, 206);
#else
    wt_qr_card_bare(s_scr, &s_qr_img, SX(48), SY(96), SQ(302), SQ(274));
#endif

    int n = qrt_encoder_parts(s_qenc);

    // THE COLUMN, top to bottom: how many squares there are, what to do with
    // them, a rule, the one control, and the artefact at the foot.
    //
    // It used to open with the signature code and close with a three line
    // paragraph about that control, which is the order a reader standing in
    // front of a looping QR with a phone in their hand needs them in exactly
    // backwards: the code is what they check AFTERWARDS against a second
    // signer, and the paragraph explained a switch whose two states are
    // visible the moment it is thrown. The paragraph is gone and the code has
    // the foot.
    //
    // mono34 for a counter and the sans 34 for a word: the mono faces are
    // ASCII only and carry no CJK, so "single QR" pointed at one would draw a
    // row of placeholder boxes in four locales. "1/2" is digits and a slash.
    s_part_lbl = mk_lbl(n > 1 ? "" : tr(STR_S_QR_SINGLE), SX(430), SY(110),
                        n > 1 ? wt_font_mono34() : wt_font34(), INK_COL);
    if (n > 1) {
        // Still a fit helper, and still with the 29px budget it was device
        // tested on: "it loops, hold steady" runs to 364px in the widest
        // locale against a 322 lane, so a fixed rung here would wrap into the
        // rule under it rather than drop one.
        wt_note(s_scr, tr(STR_S_QR_LOOP), SX(430), SY(162), SX(322), SY(29));
        // The same two periods qr_ez_cb uses. Hardcoded 250 here was harmless
        // while the control could only be off at build time; it is the second
        // half of carrying it across, and without it EASY SCAN would come back
        // ticked with the fast loop it exists to slow down.
        s_qr_tmr = lv_timer_create(qr_tick, s_qr_ez ? 600 : 250, NULL);
    }
    wt_line_rule(s_scr, SX(430), SY(214), SX(322));

    // EASY SCAN, as a ROW with a switch in it rather than a word with a tick
    // in front of it. The tick said "this is on" and "press me" with one
    // glyph, and a dimmed tick reads as a disabled control -- which is how it
    // came back from the bench. A knob that slides says which state it is in
    // AND that it has another one.
    //
    // Hand built rather than lv_switch. Nothing else on this device is an LVGL
    // widget, and a widget's own parts do not answer WT_FLAG_ACCENT_*, so the
    // first theme change would leave the knob in the old accent -- the exact
    // failure the flags exist for. Two rounded boxes cost less than that and
    // repaint with everything else. It moves into the kit the day a second
    // screen wants one.
    {
        lv_obj_t *row = lv_obj_create(s_scr);
        lv_obj_remove_style_all(row);
        lv_obj_set_pos(row, SX(430), SY(232));
        lv_obj_set_size(row, SX(322), SY(56));
        lv_obj_set_style_radius(row, SX(8), 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, WT_EDGE, 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        wt_tap_feedback(row);
        lv_obj_add_event_cb(row, qr_ez_cb, LV_EVENT_CLICKED, NULL);
        s_ez_act = row;

        // The word drops a rung when its translation cannot take the lane the
        // switch leaves -- 232px, and MAKKELIJK SCANNEN wants 270 at font23.
        // A rung down is readable; the dots would cut the only word on the
        // control.
        const char *ez = tr(STR_S_EASY_SCAN);
        // Scaled on the 3.5in: the unscaled lane was 232 px in a 193 px row,
        // so the word's box ran 50 px past the row's right edge.
        const int lane = KISS_NARROW ? SX(322) - SX(18) - EZ_TRACK_W - 10 - SX(18)
                                     : 322 - 18 - EZ_TRACK_W - 10 - 18;
        lv_point_t es;
        lv_text_get_size(&es, ez, wt_font23(), 2, 0, LV_COORD_MAX,
                         LV_TEXT_FLAG_NONE);
        const lv_font_t *ef = es.x <= lane ? wt_font23() : wt_chrome18(ez);
#if KISS_NARROW
        // Both rungs are the same 14 px here, so the rung down above buys
        // nothing and SNADNÉ SKENOVÁNÍ still wore dots. The TRACKING gives way
        // instead, 2 to 1 to 0, in the body face and then in the guarded one,
        // and a word still wider takes two lines in a row grown to hold them.
        // Dots never: this is the only word on the control.
        const lv_font_t *ez_f[2] = { wt_font23(), wt_chrome18(ez) };
        int ez_ls = 0;
        bool ez_one = false;
        lv_point_t ew;
        for (int k = 0; k < 2 && !ez_one; k++) {
            for (int ls = 2; ls >= 0; ls--) {
                lv_text_get_size(&ew, ez, ez_f[k], ls, 0, LV_COORD_MAX,
                                 LV_TEXT_FLAG_NONE);
                if (ew.x <= lane) {
                    ef = ez_f[k];
                    ez_ls = ls;
                    ez_one = true;
                    break;
                }
            }
        }
        const int ez_h = ez_one ? lv_font_get_line_height(ef)
                                : 2 * lv_font_get_line_height(ef);
        const int ez_row_h = ez_one ? SY(56) : ez_h + 4;
        lv_obj_set_height(row, ez_row_h);
        s_ez_word = wt_lbl(row, ez, SX(18), (ez_row_h - ez_h) / 2, ef, INK_COL);
        lv_obj_set_style_text_letter_space(s_ez_word, ez_ls, 0);
        lv_obj_set_width(s_ez_word, lane);
        lv_obj_set_height(s_ez_word, ez_h);
        lv_label_set_long_mode(s_ez_word, ez_one ? LV_LABEL_LONG_DOT
                                                 : LV_LABEL_LONG_WRAP);
#else
        s_ez_word = wt_lbl(row, ez, SX(18), (SY(56) - lv_font_get_line_height(ef)) / 2,
                           ef, INK_COL);
        lv_obj_set_style_text_letter_space(s_ez_word, 2, 0);
        lv_obj_set_width(s_ez_word, lane);
        lv_obj_set_height(s_ez_word, lv_font_get_line_height(ef));
        lv_label_set_long_mode(s_ez_word, LV_LABEL_LONG_DOT);
#endif

        lv_obj_t *track = lv_obj_create(row);
        lv_obj_remove_style_all(track);
        lv_obj_set_pos(track, SX(322) - SX(18) - EZ_TRACK_W,
                       (lv_obj_get_style_height(row, LV_PART_MAIN) - EZ_TRACK_H) / 2);
        lv_obj_set_size(track, EZ_TRACK_W, EZ_TRACK_H);
        lv_obj_set_style_radius(track, EZ_TRACK_H / 2, 0);
        lv_obj_set_style_bg_color(track, WT_KEY, 0);
        lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(track, 1, 0);
        lv_obj_set_style_border_color(track, WT_EDGE, 0);
        lv_obj_remove_flag(track, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(track, LV_OBJ_FLAG_SCROLLABLE);

        s_ez_knob = lv_obj_create(track);
        lv_obj_remove_style_all(s_ez_knob);
        lv_obj_set_pos(s_ez_knob, EZ_KNOB_PAD, EZ_KNOB_PAD);
        lv_obj_set_size(s_ez_knob, EZ_KNOB_D, EZ_KNOB_D);
        lv_obj_set_style_radius(s_ez_knob, EZ_KNOB_D / 2, 0);
        lv_obj_set_style_bg_opa(s_ez_knob, LV_OPA_COVER, 0);
        lv_obj_remove_flag(s_ez_knob, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(s_ez_knob, LV_OBJ_FLAG_SCROLLABLE);
    }
    ez_sync();

    // The artefact at the foot: what this device made, and the one thing on
    // the page to hold against a second signer.
    const char *scap = tr(STR_S_SIG_FP_CAP);
    // 5 px higher on the 3.5in, for the same ring DONE_TAIL_VAL_Y makes room
    // for; below the code there is only the floor, and the gap above to EASY
    // SCAN was 18.
    lv_obj_t *sc = mk_lbl(scap, SX(430), KISS_NARROW ? 204 : SY(314),
                          wt_chrome18(scap), MUT_COL);
    lv_obj_set_style_text_letter_space(sc, 2, 0);
    sig_value_pair(s_scr, SX(430), SY(342), true, wt_font_mono23());
    // Where the motion flies the code to, on this board's canvas. SX and SY are
    // the identity on the wide one; bare, the 3.5in's code flew off the panel.
    s_sig_val_x = SX(430);
    s_sig_val_y = SY(342);
    s_sig_val_f = wt_font_mono23();

#if KISS_NARROW
    lv_obj_t *done = wt_arrow_action(s_scr, tr(STR_C_DONE), false, true, SX(592),
                                     WT_ACTION_Y, SX(160), true, close_cb, NULL);
    // The subtitle's sentence, in the band's empty left lane: what to do with
    // the square, beside the control that ends the page once it is done. Two
    // lines at the band's own rung, cut after the comma where it has one, and
    // clear of DONE's word by the 12 px every band sentence keeps.
    {
        const char *sub = sg_word(STR_S_QR_SUB);
        const char *cut = strstr(sub, ", ");
        char head[96];
        const char *rest = NULL;
        if (cut && (size_t)(cut - sub) + 1 < sizeof head) {
            size_t k = (size_t)(cut - sub) + 1;          // the comma stays
            memcpy(head, sub, k);
            head[k] = 0;
            rest = cut + 2;
        }
        const char *one = rest ? head : sub;
        // Asked of the whole sentence, not the half before the comma: both
        // lines share this face, and an accented letter in the second half
        // would otherwise be drawn in a mono face that has none.
        const lv_font_t *f = wt_chrome18(sub);
        const int lh = lv_font_get_line_height(f);
        const int nl = rest ? 2 : 1;
        lv_obj_update_layout(done);
        const int w = lv_obj_get_x(done) - SX(20) - WT_ACT_X;
        const char *line[2] = { one, rest };
        for (int i = 0; i < nl; i++) {
            lv_obj_t *l = wt_lbl(s_scr, line[i], WT_ACT_X,
                                 WT_ACTION_Y + (WT_ACTION_H - nl * lh) / 2 + i * lh,
                                 f, MUT_COL);
            lv_obj_set_width(l, w);
            lv_obj_set_height(l, lh);
            lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        }
    }
#else
    wt_arrow_action(s_scr, tr(STR_C_DONE), false, true, SX(592), WT_ACTION_Y, SX(160),
                    true, close_cb, NULL);
#endif
    s_part_i = 0;
    qr_tick(NULL);                               // first part right away
}

// ---- file list ----
static void file_tap_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    snprintf(s_cur, sizeof s_cur, "%s", s_files[idx]);
    // Carried from the row to the verify screen, so the badge the owner just
    // read on the list is still there on the screen that asks them to sign. No
    // second card read: the list already asked.
    bool opened_signed = (idx >= 0 && idx < MAX_FILES && s_sig[idx])
                      || is_signed_name(s_cur);
    size_t len = 0;
    int rrc = platform_sd_read(s_cur, s_in, sizeof s_in, &len);
    lv_obj_t *parent = lv_obj_get_parent(s_scr);
    lv_obj_delete_async(s_scr); s_scr = NULL;
    if (rrc != 0) {
        mk_chrome(parent, tr(STR_S_T));
        // The filename the refusal is about, where every page names its
        // path. The trail's mono face carries a filename better than the
        // subtitle it replaces did.
        char trail[96];
        snprintf(trail, sizeof trail, "%s / %s", tr(STR_S_T), s_cur);
        wt_trail(s_scr, WT_ICON_SIGN, trail, false);
        // A refusal to sign, alone on an otherwise empty screen with 230px
        // of room under it. There is no reason for it to be the small type.
        wt_note_col(s_scr, tr(STR_S_READ_FAIL), SX(96), SY(140), SX(656), SY(100), STOP_COL);
        sd_fix_line();
        wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(592), WT_ACTION_Y,
                        SX(160), true, files_back_cb, NULL);
        return;
    }
    SIGN_LOG("SD read: %s, %u bytes", s_cur, (unsigned)len);
    int lrc = kiss_psbt_load(s_in, len, &s_sum);
    s_ack = false;                         // fresh PSBT: re-acknowledge any caution
    s_ack_flags = 0;
    s_recip_seen = false;                  // ...and read its destinations again
    s_out_page   = 0;                      // ...from the first page of them
    s_on_cautions = false;
    s_ack_t0 = 0;
    s_cur_signed = opened_signed;
    if (lrc != 0) {
        SIGN_LOG("REJECTED: not a parseable PSBT (rc %d)", lrc);
        mk_chrome(parent, tr(STR_S_T));
        char trail[96];
        snprintf(trail, sizeof trail, "%s / %s", tr(STR_S_T), s_cur);
        wt_trail(s_scr, WT_ICON_SIGN, trail, false);
        wt_note_col(s_scr, tr(STR_S_NOT_PSBT), SX(96), SY(140), SX(656), SY(100), STOP_COL);
        sd_fix_line();
        wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(592), WT_ACTION_Y,
                        SX(160), true, files_back_cb, NULL);
        return;
    }
    log_summary("SD");
    verify_screen(parent);
}

// Both dead ends on the SD path: no card in the slot, and a card with no .psbt
// on it. They render in the SD CARD tab's lane -- same card, same amber SD
// glyph, same words as when they owned a page of their own.
static void scan_pick_cb(lv_event_t *e);

// Both dead ends offer the sibling that needs no card.
//
// The instruction on these cards is right and an owner with no card reader,
// or no card, cannot follow it. The way forward was one tab away and never
// mentioned: SCAN QR needs no card at all. It is not a BAND action, because
// the tab strip above already carries SCAN QR and a second control for the
// same destination is the fault the sign band just lost -- so the card that
// states the problem is the thing that leads out of it, which is the pattern
// the setup wizard's own help card uses: "someone who does not know what this
// is will reach for the sentence, not the punctuation".
//
// Only the card takes the tap. wt_word_action makes itself clickable when it
// is handed a callback, and a clickable child inside a clickable parent fires
// the handler twice; it is handed none.
//
// And the tap opens the camera, rather than the tab the camera is on. The
// card's word is OPEN CAMERA; landing on SCAN QR instead put that identical
// word back under the owner's thumb, in the same locale, for the same
// destination, and asked for it a second time -- which reads as the first tap
// having failed. scan_pick_cb is the band's own handler on that tab, so both
// routes into the viewfinder are now one path and cannot drift apart.
//
// Cancelling needs nothing remembered. The scanner's cancel reopens SIGN on
// the remembered tab, this card only ever draws on the SD one, and
// sd_tab_build mounts the card again on its way in -- so the unmount inside
// scan_pick_cb costs the return trip nothing.

static void sd_lane_empty(lv_obj_t *p, const char *head, const char *body)
{
    lv_obj_t *card = wt_card(p, WT_LANE_X, SY(140), WT_LANE_W, SY(200));
    lv_obj_t *ic = wt_lbl(card, WT_ICON_SD, 0, 0, wt_font28(), WARN_COL);
    lv_obj_align(ic, LV_ALIGN_TOP_LEFT, SX(28), SY(26));
    lv_obj_t *h = wt_lbl(card, head, SX(76), SY(22), wt_font28(), INK_COL);
    lv_obj_set_width(h, SX(600));
    lv_label_set_long_mode(h, LV_LABEL_LONG_WRAP);
    lv_obj_update_layout(h);
    // The body keeps its lane, minus the room the way out now takes. It still
    // teaches the CARD route, which is what an owner on this tab came for.
    wt_note_col(card, body, SX(28), SY(22) + lv_obj_get_height(h) + SY(14), SX(648),
                SY(200) - SY(58) - SY(44) - lv_obj_get_height(h), MUT_COL);

    // S_OPEN_CAM, not S_SCAN_QR. The tab strip above already says SCAN QR, so
    // the card would have carried the same words twice on one screen -- and
    // act_for refused to tap either of them, which is the walk saying the same
    // thing. OPEN CAMERA ships in 21 locales, names the action rather than the
    // method, and lives on the tab whose band this card borrows, so the two
    // are never on the glass together.
    lv_obj_t *act = wt_word_action(card, WT_ICON_ARR_R, tr(STR_S_OPEN_CAM),
                                   false, wt_accent(), true, NULL, NULL);
    lv_obj_remove_flag(act, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(act, LV_ALIGN_BOTTOM_LEFT, SX(24), -SY(10));

    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(card, scan_pick_cb, LV_EVENT_CLICKED, NULL);
}

// The trail the SD branch's opened-from screens wear: how the owner got here.
static void sd_trail(void)
{
    char trail[96];
    snprintf(trail, sizeof trail, "%s / %s", tr(STR_S_T), tr(STR_S_FROM_SD));
    wt_trail(s_scr, WT_ICON_SD, trail, false);
}

// ---- the paged list ----------------------------------------------------
// The file list and the REMOVE list used to scroll behind an invisible
// scrollbar; they PAGE now, three whole rows at a time. A horizontal SWIPE
// flips the page -- the stroke's own direction is the flip's -- and the dots
// by the count line say where in the deck the owner is. The arrow chips this
// replaces were 36px targets wedged between BACK and the row chevrons, and
// the bench said so.
#define SF_ROW_H SY(76)                       // caption over a mono23 value
#if KISS_NARROW
// 48 on the 3.5in: at the scaled 50 the third row's rule sat 4 px over the
// count line at the lane's foot. 48 still holds the caption and the name with
// 8 px under the name, and the rule clears the count line by 10.
#undef SF_ROW_H
#define SF_ROW_H 48
#endif
// The REMOVE list's own row height. Its band carries a slide, so its lane is
// 222 and not 284, and its pager line sits 40 above the band at 304 instead of
// 358 -- three 76px rows would run straight through it. 60 still holds a mark,
// a filename and a 52px slide with 4px either side, and keeping THREE rows
// matters more than the 16px: a two row page turns a nine file card into five
// page flips.
// The 3.5in takes 46: at the scaled 40 the rows' 32 px knobs stood 8 apart,
// one thumb's slip from grabbing the neighbour. 46 leaves 14 between them and
// the third row still ends 12 above the pager line.
#define SF_RM_ROW_H (KISS_NARROW ? 46 : SY(60))
#define SF_PAGE   3                       // 3 * 76 = 228 in the 284 lane,
                                          // count line and dots at its foot
static int s_file_page, s_rm_page;
static int s_nfiles, s_ftotal;            // what the SD tab read off the card
static wt_pane_t s_fctx;                  // REMOVE's rows, so a flip can slide

static int sf_pages(int n) { return n > 0 ? (n + SF_PAGE - 1) / SF_PAGE : 1; }

// The count line and the page dots at the lane's foot. `warn` swaps the
// count for the more-files-than-the-list warning, which matters more. The
// dots are display only: the page moves under a finger, not a 36px chip.
// The pager foot, the same-tab page flip and the stroke reader all live in
// the kit now (wt_pager_line / wt_page_flip / wt_swipe_step): the owner asked
// for the SD list's swipe everywhere, so the plumbing moved to kiss_theme.c
// and this file keeps only the SIGN deck's own rules.

// ---- REMOVE SIGNED --------------------------------------------------------
// The card accumulates one -signed.psbt per hold and the list window is 24, so
// the device can clean up after itself rather than telling the owner to go and
// find a computer.
//
// This is a LIST, not a count. The first shape put the number of files in a
// framed card, which was wrong twice over: a card with one signed file shows
// TWO amber rows (the source and its output) beside a confirm that said "1", so
// the two readings looked like a contradiction when both were right, and the
// owner has every reason to want to drop one signature and keep another. Naming
// the files answers both -- there is nothing left to reconcile, and each one has
// its own hold.
//
// Only files named *-signed.psbt are ever listed here, which is the whole safety
// property: an unsigned PSBT cannot appear, so it cannot be picked. The honest
// caveat is that the test is the NAME, so a file someone else called
// quarterly-signed.psbt would be offered too -- which is exactly why they are
// listed by name instead of counted.
#define RM_MAX 16
static char s_rmf[RM_MAX][SD_NAME_LEN];
static int  s_rmn;
static int  s_rm_total;                 // what the card holds, listed or not

static void rm_screen(void);
static void rm_build(void);

static void rm_back_cb(lv_event_t *e)
{
    (void)e;
    files_back_cb(NULL);
}

static void rm_repaint(void)
{
    lv_obj_delete_async(s_scr); s_scr = NULL; s_sign_lbl = NULL;
    s_graph = NULL; s_graph_cap = NULL; s_locked = NULL;
    s_inert[0] = NULL; s_page_lbl = NULL;
    rm_screen();
}

static void rm_one(void *ud)
{
    int i = (int)(intptr_t)ud;
    if (i >= 0 && i < s_rmn)
        platform_sd_delete(s_rmf[i]);
    // Re-read the card rather than shuffling the array: the file either went or
    // it did not, and the next screen should say which.
    rm_repaint();
}

static void rm_all(void *ud)
{
    (void)ud;
    platform_sd_signed_scan(NULL, NULL, 0, 1);
    rm_repaint();
}

static void rm_gesture_cb(lv_event_t *e)
{
    const int step = wt_swipe_step(e);
    const int to = s_rm_page + step;
    if (!step || to < 0 || to >= sf_pages(s_rmn)) return;
    s_rm_page = to;
    wt_page_flip(&s_fctx, rm_build, step);
}

static void rm_build(void)
{
    lv_obj_t *p = s_fctx.pane;
    const int npages = sf_pages(s_rmn);
    if (s_rm_page >= npages) s_rm_page = npages - 1;
    if (s_rm_page < 0) s_rm_page = 0;
    const int base = s_rm_page * SF_PAGE;
    int shown = 0;
    for (int i = 0; i < SF_PAGE && base + i < s_rmn; i++, shown++) {
        const int idx = base + i;
        const int y = WT_LANE_Y + i * SF_RM_ROW_H;
        lv_obj_t *row = lv_obj_create(p);
        lv_obj_remove_style_all(row);
        lv_obj_set_pos(row, WT_LANE_X, y);
        lv_obj_set_size(row, WT_LANE_W, SF_RM_ROW_H);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        const bool sgn = is_signed_name(s_rmf[idx]);
        lv_obj_t *ic = wt_lbl(row, sgn ? LV_SYMBOL_OK : LV_SYMBOL_FILE, 0, 0,
                              wt_font23(), sgn ? OK_COL : MUT_COL);
        lv_obj_align(ic, LV_ALIGN_LEFT_MID, WT_LINE_PAD, 0);
        lv_obj_t *nm = wt_lbl(row, s_rmf[idx], 0, 0, wt_font_mono23(),
                              INK_COL);
        lv_obj_set_width(nm, WT_LANE_W - SX(52) - SX(170) - SX(32));
        lv_obj_set_height(nm, lv_font_get_line_height(wt_font_mono23()));
        lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
        lv_obj_align(nm, LV_ALIGN_LEFT_MID, SX(52), 0);
        // The mark alone, no label: this bar is one of up to sixteen and a
        // translated phrase on each would not fit. The WT_STOP fill runs
        // under the finger, which is the affordance doing the explaining;
        // 170 of travel is the smallest slide on the device and still a
        // deliberate gesture, not a brush.
        // The mark is cut out of the knob on the 3.5in, in the bar's own dark:
        // WT_STOP_INK is the red for words on the page, and on the red knob
        // the pale trash can stood at 1.5:1, a smudge at 14 px.
        wt_slide_rule_c(row, LV_SYMBOL_TRASH, NULL,
                        WT_LANE_W - WT_LINE_PAD - SX(170),
                        (SF_RM_ROW_H - WT_ACTION_H) / 2, SX(170),
                        KISS_NARROW ? WT_BAR : WT_STOP_INK, WT_STOP, rm_one,
                        (void *)(intptr_t)idx);
        wt_line_rule_draw(wt_line_rule(p, WT_LANE_X, y + SF_RM_ROW_H - 1,
                                       WT_LANE_W), 42 * i + 110, 320);
    }
    // The lane's foot: the warning that the card holds more than the list
    // can, else the page count, else the sentence that makes this screen
    // safe -- each file needs its own hold.
    if (s_rm_total > s_rmn) {
        char more[96];
        snprintf(more, sizeof more, tr(STR_S_FILES_MORE_FMT), s_rmn,
                 s_rm_total);
        wt_pager_line(p, more, true, s_rm_page, npages, WT_SLIDE_BOTTOM);
    } else if (npages > 1) {
        char count[96];
        snprintf(count, sizeof count, tr(STR_S_FILES_COUNT), base + 1,
                 base + shown, s_rmn);
        wt_pager_line(p, count, false, s_rm_page, npages, WT_SLIDE_BOTTOM);
    } else {
        wt_pager_line(p, tr(STR_S_RM_C_B), false, 0, 1, WT_SLIDE_BOTTOM);
    }
}

static void rm_screen(void)
{
    // Every .psbt on the card, not only our own -signed outputs. The old
    // signed-only list made this screen safe by construction and useless for
    // the other half of the job: a card full of stale unsigned drafts had no
    // way to be cleaned except a computer. Safety moved into the gesture --
    // each row is its own 1200ms hold -- and REMOVE ALL below stays scoped
    // to signed files, where a sweep cannot destroy unsigned work.
    s_rmn = platform_sd_list_psbt(s_rmf, RM_MAX, &s_rm_total);
    if (s_rmn <= 0) {                      // nothing left: the job is done
        files_back_cb(NULL);
        return;
    }

    mk_chrome(s_parent, tr(STR_S_RM_SIGNED));
    sd_trail();
    // What it COSTS, on the way in rather than on the confirm screen behind
    // each row's slide. A screen called REMOVE FILES that says nothing about
    // permanence until after the gesture has been started is telling the owner
    // at the wrong end.
    //
    // On the TITLE row, not the trail's: the trail's rule runs the full lane,
    // so a label beside the words shares a box with it and the overlap gate
    // said so. The title ends around 290 and nothing else claims that row.
    {
        lv_obj_t *pm = wt_lbl(s_scr, tr(STR_S_RM_PERMANENT), 0, SY(30),
                              wt_font23(), MUT_COL);
        lv_obj_update_layout(pm);
#if KISS_NARROW
        // The lane's right edge and the title's baseline on the 3.5in. At 776
        // scaled the words ran 13 px past the lane toward the bezel, and at
        // the scaled y they hung a line below the title they belong beside.
        lv_obj_set_x(pm, WT_LANE_X + WT_LANE_W - lv_obj_get_width(pm));
        lv_obj_t *tl = wt_screen_title(s_scr);
        if (tl) {
            lv_obj_update_layout(tl);
            lv_area_t ta, sa;
            lv_obj_get_coords(tl, &ta);
            lv_obj_get_coords(s_scr, &sa);
            const lv_font_t *tf = lv_obj_get_style_text_font(tl, LV_PART_MAIN);
            const lv_font_t *pf = lv_obj_get_style_text_font(pm, LV_PART_MAIN);
            const int base = ta.y1 - sa.y1 +
                             (lv_font_get_line_height(tf) - tf->base_line);
            lv_obj_set_y(pm, base - (lv_font_get_line_height(pf) - pf->base_line));
        }
#else
        lv_obj_set_x(pm, SX(776) - lv_obj_get_width(pm));
#endif
    }
    wt_swipe_watch(s_scr, rm_gesture_cb);
    memset(&s_fctx, 0, sizeof s_fctx);
    s_fctx.scr = s_scr;
    s_fctx.pane = wt_pane_new(&s_fctx);

    // Sweeping the card is what this screen is for, so it takes the left lane
    // and keeps its hold: the band invariant is that a TAP is never
    // irreversible, and both controls here are holds or exits.
    //
    // BEFORE rm_build, and that order is load bearing now: the slide grows the
    // band to 344, and the pager line the list draws at its foot asks the
    // screen where the band starts. Built after, it would ask a screen whose
    // band had not moved yet and print itself under the label.
    wt_slide_rule_c(s_scr, tr(STR_S_RM_ALL), tr(STR_G_FW_KEEP_HOLDING),
                    WT_ACT_X, WT_ACTION_Y_SLIDE, SX(300), WT_STOP_INK, WT_STOP,
                    rm_all, NULL);
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(592), WT_ACTION_Y, SX(160),
                    true, rm_back_cb, NULL);
    rm_build();
}

static void rm_open_cb(lv_event_t *e)
{
    (void)e;
    s_rm_page = 0;                        // a fresh entry lands on page one
    lv_obj_delete_async(s_scr); s_scr = NULL; s_sign_lbl = NULL;
    s_graph = NULL; s_graph_cap = NULL; s_locked = NULL;
    s_inert[0] = NULL; s_page_lbl = NULL;
    rm_screen();
}

// The caption wears the file's STATE colour, which wt_line_row does not
// offer. Found by its text among the row's labels -- never by child index,
// which shifts the day the kit grows a part (the bracket strip learned that
// the hard way).
static void sf_cap_col(lv_obj_t *row, const char *cap, lv_color_t col)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(row); i++) {
        lv_obj_t *ch = lv_obj_get_child(row, i);
        if (lv_obj_check_type(ch, &lv_label_class) &&
            lv_obj_get_user_data(ch) != WT_LINE_VAL_TAG &&
            strcmp(lv_label_get_text(ch), cap) == 0) {
            lv_obj_set_style_text_color(ch, col, 0);
            return;
        }
    }
}

static void files_build(void);
static void sign_tab_go(int tab);

// The swipe, on the SIGN page: the whole page is one horizontal deck --
// [SCAN QR] [SD CARD p1..pN] -- so a stroke moves through the SD list's
// pages first and crosses the tab boundary at either end of them. The
// stroke can start anywhere -- a row, the glass under the rows, the count
// line -- because the gesture bubbles to the page. Not while [ ? ] is open:
// the explainer is a toggle, not a position on the deck.
static void files_gesture_cb(lv_event_t *e)
{
    if (s_choose_help) return;
    const int step = wt_swipe_step(e);
    if (!step) return;
    if (s_cctx.tab == 1 && s_nfiles > 0) {
        const int to = s_file_page + step;
        if (to >= 0 && to < sf_pages(s_nfiles)) {
            s_file_page = to;
            wt_page_flip(&s_cctx, files_build, step);
            return;
        }
    }
    sign_tab_go(s_cctx.tab + step);
}

// One page of files, three line rows on the lane. The state is the caption
// and the filename is the value, which is what ends the fight the old rows
// held between a long filename and its tag: each has a line of its own now,
// and the filename gets the whole 704 at mono23.
//
// THREE states, because there are three kinds of file here and the first
// version of this said the same words about two of them. Signing one
// transaction turns its source amber AND drops its output in as a new row;
// when both read SIGNED ALREADY in the same colour it looks like the device
// contradicting itself. It never was: the source is a transaction that has
// been signed, the output IS the signature.
//
//   *-signed.psbt        the signature itself   OK, a finished thing
//   source with one      you already did this   WARN, do not redo it
//   anything else        still to do            MUT
static void files_build(void)
{
    lv_obj_t *p = s_cctx.pane;
    const int npages = sf_pages(s_nfiles);
    if (s_file_page >= npages) s_file_page = npages - 1;
    if (s_file_page < 0) s_file_page = 0;
    const int base = s_file_page * SF_PAGE;
    int shown = 0;
    for (int i = 0; i < SF_PAGE && base + i < s_nfiles; i++, shown++) {
        const int idx = base + i;
        const int y = WT_LANE_Y + i * SF_ROW_H;
        const bool is_out = is_signed_name(s_files[idx]);
        const char *tag = is_out ? tr(STR_S_ROW_SIGNATURE)
                        : s_sig[idx] ? tr(STR_S_SIGNED_ALREADY)
                                     : tr(STR_S_FILE_UNSIGNED);
        // Same fold as the title and the done screen: this is the ONE screen
        // where the name is what the owner is choosing between, so the half
        // that distinguishes has to be the half that survives.
        char fold[SD_NAME_LEN + 8];
        // The 3.5in folds to the value lane the row actually gives the name
        // (the arrow's 28 and 18 of gap off the right, the row's pad off the
        // left). SX(220) held back 132 px there, so a long export name lost
        // its middle beside 90 px of empty row.
        wt_name_fold(s_files[idx], wt_font_mono23(),
                     KISS_NARROW ? WT_LANE_W - 4 - 24 - 18 - WT_LINE_PAD
                                 : WT_LANE_W - SX(220),
                     fold, sizeof fold);
        lv_obj_t *row = wt_line_row(p, WT_LANE_X, y, WT_LANE_W, SF_ROW_H,
                                    tag, fold, wt_font_mono23(),
                                    INK_COL, NULL, NULL, file_tap_cb,
                                    (void *)(intptr_t)idx);
        if (is_out || s_sig[idx])
            sf_cap_col(row, tag, is_out ? OK_COL : wt_ink_for(WARN_COL));
        wt_line_rule_draw(wt_line_rule(p, WT_LANE_X, y + SF_ROW_H - 1,
                                       WT_LANE_W), 42 * i + 110, 320);
    }
    // The lane's foot, one line: the warning when the card holds more than
    // the list window (the file that matters may be one of the missing), the
    // page count when the list pages, else the sort-order hint -- the only
    // time the hint earns the slot.
    if (s_ftotal > s_nfiles) {
        char more[96];
        snprintf(more, sizeof more, tr(STR_S_FILES_MORE_FMT), s_nfiles,
                 s_ftotal);
        wt_pager_line(p, more, true, s_file_page, npages, WT_CONTENT_BOTTOM);
    } else if (npages > 1) {
        char count[96];
        snprintf(count, sizeof count, tr(STR_S_FILES_COUNT), base + 1,
                 base + shown, s_nfiles);
        wt_pager_line(p, count, false, s_file_page, npages, WT_CONTENT_BOTTOM);
    } else {
        wt_pager_line(p, tr(STR_S_FILES_HINT), false, 0, 1, WT_CONTENT_BOTTOM);
    }
}

// The SD CARD tab's lane: mount, list, and either the rows or the reason
// there are none. The "SD card ready" tick and the choose-the-file subtitle
// are both gone -- a tab reading files off the card is the readiness.
static void sd_tab_build(lv_obj_t *p)
{
    s_src = SRC_SD;
    if (platform_sd_mount() != 0) {
        s_nfiles = 0;
        sd_lane_empty(p, tr(STR_S_NO_SD), tr(STR_S_INSERT_CARD));
        return;
    }
    s_nfiles = platform_sd_list_psbt(s_files, MAX_FILES, &s_ftotal);
    // Which of these have a signature already sitting on the card, and how many
    // signed outputs are there to sweep. ONE pass answers both, so the badges
    // and the REMOVE action's existence can never disagree with each other.
    s_nsig = platform_sd_signed_scan(s_files, s_sig, s_nfiles > 0 ? s_nfiles : 0,
                                     0);
    if (s_nsig < 0) s_nsig = 0;
    if (s_nfiles <= 0) {
        s_nfiles = 0;
        sd_lane_empty(p, tr(STR_S_NO_PSBT_FILES), tr(STR_S_COORD_SAVE));
        return;
    }
    files_build();
}

// What the device concluded about a PSBT, in one serial line.
//
// reason[] is the whole point: it carries the STOP root cause in plain English
// straight from kiss_psbt.c ("input is not this wallet's", "wrong network:
// mainnet transaction", "sighash is not ALL"), which is otherwise only ever
// seen translated on a screen with no way to copy it off.
//
// n_sp_in is here because it disambiguates the one refusal that lies about
// itself. A received silent-payment coin has no BIP32 keypath by design, so a
// coordinator that omits BIP376's PSBT_IN_SP_TWEAK leaves nothing to prove
// ownership with, and the input is rejected as though it belonged to a
// stranger. n_sp_in = 0 alongside that reason means the tweak field never
// arrived, not that the coin is foreign.
static void log_summary(const char *src)
{
    (void)src;
    SIGN_LOG("%s PSBT: %u in (%u silent-payment), %u out (%u SP), "
             "%u unknown fields, purpose %u, %s, status %d",
             src, (unsigned)s_sum.n_in, (unsigned)s_sum.n_sp_in,
             (unsigned)s_sum.n_out, (unsigned)s_sum.n_sp,
             (unsigned)s_sum.n_unknown, (unsigned)s_sum.purpose,
             s_sum.testnet ? "testnet" : "mainnet", (int)s_sum.status);
    SIGN_LOG("%s ownership: device fp %02x%02x%02x%02x, input0 fp "
             "%02x%02x%02x%02x from %u keypath(s) -> %s",
             src,
             s_sum.our_fp[0], s_sum.our_fp[1], s_sum.our_fp[2], s_sum.our_fp[3],
             s_sum.in0_fp[0], s_sum.in0_fp[1], s_sum.in0_fp[2], s_sum.in0_fp[3],
             (unsigned)s_sum.in0_keypaths,
             s_sum.in0_keypaths == 0 ? "NO DERIVATION SENT"
             : memcmp(s_sum.our_fp, s_sum.in0_fp, 4) == 0 ? "match"
                                                          : "MISMATCH");
    if (s_sum.reason[0])
        SIGN_LOG("%s PSBT reason: %s", src, s_sum.reason);
}

// ---- QR source: kiss_scan drives the camera; we get the assembled PSBT ----
static void ecash_done_cb(void)
{
    kiss_sign_open(s_parent);                           // back to the chooser
}

static void scan_done_cb(const uint8_t *psbt, size_t len, int fmt)
{
    // An ecash vault page's QR is JSON, where a PSBT is binary: it goes to the
    // ecash screens, which review it against their own spec and refuse what
    // they cannot read. Nothing of it reaches the PSBT parser.
    if (kiss_ecash_ui_wants(psbt, len)) {
        SIGN_LOG("QR assembled: %u bytes of ecash, fmt %d", (unsigned)len, fmt);
        kiss_ecash_ui_open(s_parent, psbt, len, ecash_done_cb);
        return;
    }
    s_src = SRC_QR;
    s_qr_fmt = fmt;
    snprintf(s_cur, sizeof s_cur, "%s", tr(STR_S_SCANNED_TX));
    // Truncating fed kiss_psbt_load the front half of a transaction and let it
    // report on whatever parsed. The scanner caps at sizeof s_in before this is
    // reached, so nothing arrives here oversized -- and it stays that way for a
    // reason rather than by luck.
    int lrc = -1;
    if (len > sizeof s_in) {
        SIGN_LOG("REJECTED: %u bytes past the %u-byte input workspace",
                 (unsigned)len, (unsigned)sizeof s_in);
        len = 0;
    } else {
        memcpy(s_in, psbt, len);
        SIGN_LOG("QR assembled: %u bytes, fmt %d", (unsigned)len, fmt);
        log_psbt_hex(s_in, len);
        lrc = kiss_psbt_load(s_in, len, &s_sum);
    }
    s_ack = false;                         // fresh PSBT: re-acknowledge any caution
    s_ack_flags = 0;
    s_recip_seen = false;                  // ...and read its destinations again
    s_out_page   = 0;                      // ...from the first page of them
    s_on_cautions = false;
    s_ack_t0 = 0;
    s_cur_signed = false;
    if (lrc != 0) {
        SIGN_LOG("REJECTED: not a parseable PSBT (rc %d)", lrc);
        mk_screen(s_parent, tr(STR_S_T), s_cur);
        wt_note_col(s_scr, tr(STR_S_SCAN_NOT_PSBT), SX(48), SY(140), SX(704), SY(232), STOP_COL);
        wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(592), WT_ACTION_Y,
                        SX(160), true, choose_back_cb, NULL);
        return;
    }
    log_summary("QR");
    verify_screen(s_parent);
}

static void scan_cancel_cb(void)
{
    kiss_sign_open(s_parent);                           // back to the chooser
}

static void scan_pick_cb(lv_event_t *e)
{
    (void)e;
    platform_sd_unmount();     // the QR path never reads the card, and the
                               // SD tab may have left it mounted
    lv_obj_delete_async(s_scr); s_scr = NULL;
    kiss_scan_open(s_parent, scan_done_cb, scan_cancel_cb);
}

// ---- MESSAGE source: one QR code of text, read whole ----------------------
// Its own scan, not the transaction one: that scan assembles PSBT frames and
// answers "not a transaction" to anything else, a message request included,
// and this one hands the first code it reads to the message screens, which
// refuse everything that is not a message request (kiss_msgsign.h).
static void msg_done_cb(void)
{
    kiss_sign_open(s_parent);                           // back to the MESSAGE tab
}

static void msg_text_cb(const char *txt, size_t len)
{
    SIGN_LOG("message QR: %u bytes", (unsigned)len);
    kiss_msg_ui_open(s_parent, txt, len, msg_done_cb);
}

static void msg_pick_cb(lv_event_t *e)
{
    (void)e;
    if (!s_scr) return;        // a second tap before the page is gone
    platform_sd_unmount();     // as above: the SD tab may have left it mounted
    lv_obj_delete_async(s_scr); s_scr = NULL;
    kiss_scan_open_raw(s_parent, KISS_SCAN_TASK_MSG, msg_text_cb, scan_cancel_cb);
}

// The MESSAGE tab's lane: what a signed message is for, in one line, on a
// card. The band under it carries OPEN CAMERA, as it does on SCAN QR, so the
// word is on the glass once; the card takes the tap too, the way SCAN QR's
// picture does.
static void msgteach_build(lv_obj_t *p)
{
    lv_obj_t *card = wt_card(p, WT_LANE_X, SY(140), WT_LANE_W, SY(132));
    lv_obj_t *ic = wt_lbl(card, WT_ICON_SIGN, 0, 0, wt_font28(), wt_accent());
    lv_obj_add_flag(ic, WT_FLAG_ACCENT);
    lv_obj_align(ic, LV_ALIGN_TOP_LEFT, SX(28), SY(26));
    wt_note_col(card, tr(STR_MS_TAB_LINE), SX(76), SY(22), SX(600),
                SY(132) - 2 * SY(22), INK_COL);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(card, msg_pick_cb, LV_EVENT_CLICKED, NULL);
}

// ---- the SIGN page: three tabs and the [ ? ] ------------------------------
// The RECEIVE shape, exactly: a bracket strip with the two ways a transaction
// arrives and the message to sign, the [ ? ] pinned past the divider, and the
// lane swapping under them. The old chooser -- two floating boxes under an empty strip row --
// read as an unfinished page, and the bench said so.
static void choose_help_cb(lv_event_t *e);

// The SCAN QR tab's lane: the airgap, drawn, and one instruction. It held a
// WHAT A SCAN CAN DO list here and the bench called it a lecture -- every
// fact on it is already behind the [ ? ] ("builds the transaction, cannot
// sign", "nothing moves until this signer signs it"), so the first look is
// now the picture and the one line the camera actually needs.
static void scanteach_build(lv_obj_t *p)
{
    // The airgap drawn, not the chip row: the machines themselves, with the
    // dashed break between them, are the picture this page opens on. The
    // whole figure is a tap target for the camera too -- the picture shows
    // the act, so the picture may start it.
    lv_obj_t *row = wt_diagram_airgap(p);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_translate_x(row, 0, 0);
    lv_obj_set_style_translate_x(row, SX(4), LV_STATE_PRESSED);
    lv_obj_add_event_cb(row, scan_pick_cb, LV_EVENT_CLICKED, NULL);
    // Centered in the band with the instruction hanging under it: the pair
    // sits a little above the middle so diagram + line read as one figure.
    lv_obj_update_layout(row);
    // SY(118): the band starts under the tab strip on either board. Bare, the
    // 3.5in centred the picture on a band beginning at 118 with 136 px of
    // room for a 144 px figure, and the instruction crossed the floor by 8.
    const int band = SY(118), bandh = WT_CONTENT_BOTTOM - band;
    const lv_font_t *nf = wt_chrome23(tr(STR_S_POINT_CAM));
    lv_point_t ns;
    lv_text_get_size(&ns, tr(STR_S_POINT_CAM), nf, 0, 0, LV_COORD_MAX,
                     LV_TEXT_FLAG_NONE);
    const int gap = SY(26);
    const int total = lv_obj_get_height(row) + gap + ns.y;
    const int top = band + (bandh - total) / 2;
    lv_obj_set_pos(row, WT_LANE_X + (WT_LANE_W - lv_obj_get_width(row)) / 2,
                   top);
    lv_obj_t *note = wt_lbl(p, tr(STR_S_POINT_CAM), 0, 0, nf, WT_MUT);
    const int nw = ns.x > WT_LANE_W ? WT_LANE_W : ns.x;   // a parked locale
    lv_obj_set_width(note, nw);                           // may run long
    lv_obj_set_height(note, lv_font_get_line_height(nf));
    lv_label_set_long_mode(note, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(note, WT_LANE_X + (WT_LANE_W - nw) / 2,
                   top + lv_obj_get_height(row) + gap);
}

// The lane, per tab -- or the [ ? ] explainer over either: the numbered flow
// survives as the fact rows (who acts first, what comes back, who
// broadcasts) and the PSBT definition as the paragraph above them.
static void sign_tab_build(void)
{
    lv_obj_t *p = s_cctx.pane;
    if (s_choose_help) {
        wt_fact_t facts[3] = {
            // BUILD, SIGN, SEND. It was a pencil for "builds it", the
            // signature glyph for "signs it" and an upload arrow for
            // "broadcasts" -- and a pencil is what you SIGN with, so the
            // first two marks were the wrong way round. The bench: "instead
            // of a pencil icon for builds it, use a build icon".
            //
            // A wrench and a satellite dish would be better still and neither
            // is in SYMS; one font rebuild in this branch is enough, and
            // these three are already there. The gear is a machine
            // assembling, the signature glyph is the signature, and WIFI is
            // the only mark in the set that means "out to the network".
            { .cap = tr(STR_S_HELP_F1C), .val = tr(STR_S_HELP_F1V),
              .icon = LV_SYMBOL_SETTINGS },
            { .cap = tr(STR_S_HELP_F2C), .val = tr(STR_S_HELP_F2V),
              .icon = WT_ICON_SIGN },
            { .cap = tr(STR_S_HELP_F3C), .val = tr(STR_S_HELP_F3V),
              .icon = LV_SYMBOL_WIFI },
        };
        // "PSBT" carries the emphasis: it is the one word this page exists
        // to teach, and the bench asked for it to stand out of the sentence.
        wt_explain_hi(p, tr(STR_S_HELP_HEAD), tr(STR_S_HELP_BODY), "PSBT",
                      facts, 3);
        return;
    }
    if (s_cctx.tab == 0)      scanteach_build(p);
    else if (s_cctx.tab == 1) sd_tab_build(p);
    else                      msgteach_build(p);
}

// The band's LEFT action belongs to the tab -- OPEN CAMERA on one, REMOVE
// FILES on the other -- so unlike RECEIVE's static band it rebuilds on every
// tab change. BACK is built once and stays.
static lv_obj_t *s_band_act;

static void sign_band_update(void)
{
    if (s_band_act) { lv_obj_delete(s_band_act); s_band_act = NULL; }
    if (s_choose_help) return;
    if (s_cctx.tab == 0) {
        // The camera's own mark on the label: the bench read the bare words
        // as easy to miss under a picture that says nothing about tapping.
        char cam[WT_ICON_TEXT_MAX];
        wt_icon_text(cam, sizeof cam, WT_ICON_CAMERA, tr(STR_S_OPEN_CAM));
        s_band_act = wt_arrow_action(s_scr, cam, false, true,
                                     WT_ACT_X, WT_ACTION_Y, 0, false,
                                     scan_pick_cb, NULL);
    } else if (s_cctx.tab == 2) {
        // The same word and mark as the SCAN QR tab: it opens the same
        // camera, on the message scan.
        char cam[WT_ICON_TEXT_MAX];
        wt_icon_text(cam, sizeof cam, WT_ICON_CAMERA, tr(STR_S_OPEN_CAM));
        s_band_act = wt_arrow_action(s_scr, cam, false, true,
                                     WT_ACT_X, WT_ACTION_Y, 0, false,
                                     msg_pick_cb, NULL);
    } else if (s_nfiles > 0) {
        // Opens a confirm-by-hold screen, so a tap here is never
        // irreversible; WT_WARN says what kind of door it is.
        s_band_act = wt_arrow_action(s_scr, tr(STR_S_RM_SIGNED), false, false,
                                     WT_ACT_X, WT_ACTION_Y, 0, false,
                                     rm_open_cb, NULL);
        for (uint32_t i = 0; i < lv_obj_get_child_count(s_band_act); i++) {
            lv_obj_t *ch = lv_obj_get_child(s_band_act, i);
            lv_obj_set_style_text_color(ch, wt_ink_for(WARN_COL), 0);
            lv_obj_remove_flag(ch, WT_FLAG_ACCENT);
        }
    }
}

static void sign_go_build(void)
{
    sign_tab_build();
    sign_band_update();
}

static void sign_tab_go(int tab)
{
    if (tab < 0 || tab > 2) return;      // the deck ends where the strip does
    // A real tab is also the way back from [ ? ]: tapping the one already
    // selected re-lands on its lane, which wt_pane_go's same-tab refusal
    // would otherwise swallow.
    if (s_choose_help && tab == s_cctx.tab) { choose_help_cb(NULL); return; }
    s_choose_help = false;
    if (tab == 1 && tab != s_cctx.tab) s_file_page = 0;  // fresh look
    // Re-tapping SD CARD mid-deck goes back to the top of the list -- the
    // one place a tap still moves the pages, and the way home from page
    // three without three swipes.
    if (tab == 1 && tab == s_cctx.tab && s_file_page > 0) {
        s_file_page = 0;
        wt_page_flip(&s_cctx, files_build, -1);
        return;
    }
    wt_pane_go(&s_cctx, tab, false, sign_go_build);
}

static void sign_tab_cb(lv_event_t *e)
{
    sign_tab_go((int)(intptr_t)lv_event_get_user_data(e));
}

static void choose_help_cb(lv_event_t *e)
{
    (void)e;
    s_choose_help = !s_choose_help;
    // wt_pane_go refuses a same-tab call, so this is its swap by hand -- the
    // same hand swap KEYS and RECEIVE do. [ ? ] never highlights, and the
    // strip releases the tab behind it for as long as the explainer is up.
    wt_tabs_flex_help(s_cctx.tabs, s_cctx.tab, s_choose_help);
    const bool was_moving = s_cctx.entering;
    wt_pane_stop(&s_cctx);
    if (was_moving && s_cctx.pane) {
        lv_obj_delete(s_cctx.pane);
        s_cctx.pane = NULL;
    }
    s_cctx.pane_out = s_cctx.pane;
    s_cctx.pane = wt_pane_new(&s_cctx);
    sign_tab_build();
    wt_accent_restyle(s_cctx.pane);
    const int dir = s_choose_help ? 1 : -1;
    wt_pane_enter(&s_cctx, dir, false);
    wt_pane_exit(&s_cctx, dir);
    sign_band_update();
}

// BACK SHUTS THE [ ? ] FIRST -- see the note on kiss_settings.c's
// settings_back_cb. The explainer is a pane swap on this screen too, so the
// page's own back was running for a press that meant "close the explainer",
// and the owner lost the file list they had picked from.
//
// Not folded into close_cb: kiss_sign_close routes the idle auto-lock there.
static void choose_lane_back_cb(lv_event_t *e)
{
    if (s_choose_help) { choose_help_cb(NULL); return; }
    close_cb(e);
}

void kiss_sign_open(lv_obj_t *parent)
{
    if (s_scr) return;
    s_parent = parent;
    s_scr = wt_chrome(parent, tr(STR_S_T));
    s_choose_help = false;               // a view, not a remembered state
    s_band_act = NULL;                   // died with the last screen
    // remembered across reopens
    const int tab = s_cctx.tab == 1 || s_cctx.tab == 2 ? s_cctx.tab : 0;
    // A fresh entry starts the list at the top; only the one-step-back path
    // returns to the page the owner was reading.
    if (!s_keep_page) s_file_page = 0;
    s_keep_page = false;
    memset(&s_cctx, 0, sizeof s_cctx);
    s_cctx.scr = s_scr;
    s_cctx.tab = tab;
    wt_tab_t t[3] = {
        { .icon = WT_ICON_QR, .label = tr(STR_S_SCAN_QR) },
        { .icon = WT_ICON_SD, .label = tr(STR_S_FROM_SD) },
        { .icon = WT_ICON_SIGN, .label = tr(STR_S_MSG_TAB) },
    };
    s_cctx.select = wt_tabs_flex_select;
    s_cctx.tabs = wt_tabs_flex(s_scr, t, 3, s_cctx.tab, sign_tab_cb);
    wt_pane_tabs_watch(&s_cctx);
    // No band hint: the left lane belongs to the tab's action, so the mark's
    // breathing is the whole first-run invitation, as on RECEIVE.
    wt_help_tab(s_scr, NULL, choose_help_cb, NULL);
    wt_swipe_watch(s_scr, files_gesture_cb);
    s_cctx.pane = wt_pane_new(&s_cctx);
    sign_tab_build();
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(592), WT_ACTION_Y, SX(160),
                    true, choose_lane_back_cb, NULL);
    sign_band_update();
}
