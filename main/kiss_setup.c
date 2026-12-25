// Step 7: first-boot seed wizard.
//   NEW:     word count -> camera entropy -> words on screen (write them down)
//            -> prove-backup quiz (3 rounds, 4 choices) -> stored.
//   RESTORE: word count -> type words (letter keyboard + wordlist autocomplete)
//            -> BIP39 checksum -> stored.
// The passphrase is NOT part of this file: after done_cb the caller runs the
// type-twice login (kiss_login_open_setup), where the fingerprint gets
// recorded. Compiled in both builds; sim feeds entropy via kiss_setup_entropy.
#include "kiss_setup.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "flag_imgs.h"
#include "i18n.h"
#include "kiss_crypto.h"   // kiss_entropy_mix3: camera + chip + taps -> seed
#include "kiss_kef.h"      // encrypted backups arriving through restore
#include "kiss_scan.h"     // kiss_scan_open_raw: the seed and backup QR door
#include "kiss_seed.h"
#include "kiss_cardtask.h" // a Satochip card signs; a SeedKeeper card keeps the words
#define SK_ROW_NAME 72
#include "kiss_ui.h"       // the borrowed KEF password keyboard
#include "kiss_settings.h"   // kiss_lang_picker_open: first-boot language switch
#include "kiss_tapent.h"   // source 3: the timing of the user's own taps
#include "kiss_dice.h"     // alternate path: verifiable off-device dice rolls
#include "kiss_lastword.h"
#include "kiss_fpfind.h"     // SEARCH BY FINGERPRINT, over the check screen
#include "kiss_lookalike.h"
#include "kiss_rehearse.h" // cards path: the checksum valid last words
#include "kiss_cards_q.h"  // and whether those words were drawn or chosen
#include "platform_sd.h"     // the proof needs a card before it can start
#include "kiss_theme.h"
#include "kiss_wipe.h"

// memset can be optimized away once the compiler sees a buffer is dead, and
// every wipe in this file is exactly that shape: the last read of the seed,
// the mnemonic or a source of entropy is the line above the wipe. libwally is
// not linked into the simulator build of this translation unit, so this is the
// same volatile store loop kiss_scan.c and kiss_seed_sd.c already carry
// rather than a fourth spelling of the idea.
#include "kiss_ui.h"

#ifndef SIMULATOR
#include "camera_spike.h"
#include "esp_cpu.h"         // esp_cpu_get_cycle_count: where the tap entropy is
#include "esp_random.h"      // esp_fill_random: TRNG when the camera never ran
#include "esp_timer.h"       // esp_timer_get_time
#endif

#include "main.h"   // kiss_begin_setup owns the whole hand-off; see the note there

#define BG_COL   WT_BG
#define INK_COL  WT_INK
#define MUT_COL  WT_MUT
#define KEY_COL  WT_KEY
#define OK_COL   WT_OK
#define WARN_COL WT_WARN
#define STOP_COL WT_STOP

#define QUIZ_ROUNDS 3

static lv_obj_t *s_scr;
static lv_obj_t *s_parent;
static void (*s_done)(void);

static char s_w[24][12];        // the mnemonic under construction, word by word
static int s_nw;                // words collected so far
static int s_count;             // 12 or 24
static int s_wpage;             // which 12-word page the reveal is showing
static bool s_restore;
static bool s_verify;           // reuse the restore keypad to CHECK the paper backup
static bool s_verify_ok;        // result returned to the caller after this check
static bool s_verify_pass;      // ...and the passphrase leg was asked for
static bool s_verify_full;      // ...and it passed: words AND passphrase
static uint32_t s_verify_gen;   // the session the check was opened in
// The typed words, kept only while the passphrase leg needs them: that leg
// derives from what was typed, never from storage. Wiped by verify_words_wipe.
static char s_vwords[WSEED_MAX_MNEMONIC];
static bool s_load;             // AMNESIC per-session load, not first-boot setup
static int s_sd_problem;         // WSEED_ERR_* shown by the missing-card gate

static int s_quiz_round;
static int s_quiz_pos;          // word index being asked this round
static int s_quiz_correct;     // which of the 4 answers is right
#ifndef KISS_SIM_WALK
// Which third each round samples, shuffled. Absent only from the scripted walk,
// which pins the positions so its taps land; every build a person drives -- the
// device and the interactive simulator alike -- asks a real question.
static int s_quiz_band[QUIZ_ROUNDS];
#endif
static int s_quiz_asked[QUIZ_ROUNDS];   // positions already asked this pass

static char s_prefix[12];       // restore: letters typed for the current word
static lv_obj_t *s_word_lbl, *s_sug[3];

// cards mode (BLIND DRAW): 11 or 23 words drawn blind from the cut up BIP39
// word list and typed on the restore keyboard, then a last word picked from the
// checksum valid candidates. No machine randomness enters the seed.
//
// The identifiers still say "cards" because that was the first medium; the
// owner-facing copy deliberately does not, since the list can equally be 3D
// printed as tiles and shaken in a bag, and "deck" was read as playing cards.
static bool s_cards;
static bool s_dice;                     // the count screen is on the way to the keypad
static unsigned s_base = 6;             // 6 for a die, 2 for a coin. The hand
                                        // entered path is ONE path in two bases;
                                        // this is the only thing that differs.
static void (*s_whatseed_ret)(void);    // where the seed explainer's BACK returns
static uint16_t s_cand[WLAST_MAX];   // checksum valid last word indices
static int s_ncand, s_cpage;
// The typed words as wordlist indices, and what the judge made of them. Only
// ever filled on the cards path; see cards_cksum_open.
static uint16_t s_cidx[24];
static kiss_cards_q_t s_cq;

static void choose_screen(void);
static void count_screen(void);
static void kef_sd_open_restore_cb(lv_event_t *e);
static void kef_sd_open_load_cb(lv_event_t *e);
static void whatseed_count_cb(lv_event_t *e);   // the seed explainer, count screen door
// The locked-backup scan is offered on both restore doors -- the wizard's
// count screen and the amnesic per-session load. Same decoder, same staging;
// only the way back differs.
static void restore_scan_cb(lv_event_t *e);
static void cancel_cb(lv_event_t *e);
static void how_screen(void);
static void goto_how_cb(lv_event_t *e);
static bool s_qr_from_restore;
static void entropy_screen(void);
static void dice_screen(void);
static void method_screen(void);
static void ent_fail_screen(void);
static void rcpt_screen(const uint8_t tags[8], bool lens);
static void words_screen(void);
static void quiz_screen(void);
static void restore_screen(void);
static void cards_intro_screen(void);
// The one restore-failed screen; see the definition beside the cards verdict
// helpers it borrows its evidence from.
static void check_screen(bool degenerate);
static void slips_forget(void);
static void stage_fail_screen(int rc);
static void goto_method_cb(lv_event_t *e);
static void cards_cksum_open(void);
static void cards_cksum_screen(void);
static void cards_warn_screen(void);
static void cards_block_screen(void);
static void cards_pick_screen(void);
static void verify_finish(void);
static void verify_finish_exit(void);

static void load_screen_fwd(void);
// BACK from the word-count screen: first-boot came from choose, an amnesic
// session came from the load screen
static void goto_choose_cb(lv_event_t *e)
{
    (void)e;
    if (s_load) load_screen_fwd(); else choose_screen();
}
static void goto_restore_cb(lv_event_t *e) { (void)e; restore_screen(); }
static void card_open_cb(lv_event_t *e);

bool kiss_setup_active(void) { return s_scr != NULL; }

bool kiss_setup_verify_succeeded(void) { return s_verify_ok; }
bool kiss_setup_verify_full(void)      { return s_verify_full; }
uint32_t kiss_setup_verify_generation(void) { return s_verify_gen; }

static void verify_words_wipe(void) { kiss_wipe(s_vwords, sizeof s_vwords); }

static void wipe_state(void)
{
    kiss_fpfind_close();              // a search holds the typed words too
    memset(s_w, 0, sizeof s_w);
    memset(s_prefix, 0, sizeof s_prefix);
    s_nw = 0;
    // The candidate set narrows the last word to 128 (or 8) possibilities for
    // a seed the owner may still finish elsewhere, so it wipes with the words.
    s_cards = false;
    s_dice = false;
    s_base = 6;
    s_whatseed_ret = NULL;
    memset(s_cand, 0, sizeof s_cand);
    s_ncand = 0;
    s_cpage = 0;
    // Same argument: the indices ARE the typed words, in a smaller container.
    memset(s_cidx, 0, sizeof s_cidx);
    s_cq = (kiss_cards_q_t){0};
    slips_forget();                 // the repairs are the typed words, one changed
}

static void card_stop(void);

// Opened by a screen of an open session (the backup check from Settings, or
// the one ADD A PASSPHRASE offers), not by setup or RECOVER. Only then is the
// wizard the lock's to close, and only then does it run on a clock. The
// caller says which, at creation; see kiss_setup_open_verify.
static bool s_session_owned;

bool kiss_setup_session_active(void) { return s_scr != NULL && s_session_owned; }

static void close_all(void)
{
    s_session_owned = false;
    wipe_state();
    verify_words_wipe();
    card_stop();
    if (s_scr) { lv_obj_delete_async(s_scr); s_scr = NULL; }
}

// A storage readiness check necessarily opens the sealed file, because a
// mounted card may still contain the wrong, corrupt, or incomplete wallet
// file. Keep the plaintext lifetime to this stack frame and defeat dead-store
// elimination explicitly; the normal login will load it again only after this
// gate succeeds.
static void setup_wipe(void *ptr, size_t n)
{
    volatile uint8_t *p = ptr;
    while (n--) *p++ = 0;
}

int kiss_setup_sd_status(void)
{
    char words[WSEED_MAX_MNEMONIC];
    int rc = kiss_seed_load(words, sizeof words);
    setup_wipe(words, sizeof words);
    return rc;
}

// ---- shared widgets: thin wrappers over the kiss_theme kit ----

// Every pointer this file keeps into a screen: the tap counter's, the camera
// entropy screen's, the dice screen's. Each group is already reset by its own
// builder, which is why nothing has ever dereferenced one -- but only the
// builder resets it, so between leaving a group's screen and coming back the
// statics name objects that no longer exist. Nulling them where the screen
// actually dies is never wrong: the children are freed with it either way, and
// anything that expected a group to survive a rebuild was already reading
// memory that had been handed back. Defined below the three groups it clears.
static void widgets_drop(void);

static void mk_screen(const char *title, const char *sub)
{
    if (s_scr) { lv_obj_delete_async(s_scr); s_scr = NULL; }
    widgets_drop();
    s_scr = wt_screen(s_parent, title, sub);
    wt_chrome_head(s_scr);
    // A wizard page takes every touch that lands on it: whatever is under it
    // (a login, a screen of the session) is not the owner's to tap through.
    lv_obj_add_flag(s_scr, LV_OBJ_FLAG_CLICKABLE);
}

// wt_screen's subtitle is deliberately one line: it has to land clear of the
// y=96 content line every screen builds against. Two setup screens were
// written with a two-sentence subtitle, so that one line could never hold them
// and both rendered the page's own explanation at font14. Both have their
// first content well below 96 -- the quiz question at 128, the entropy body at
// 140 -- so they draw the subtitle themselves with the second line they need.
static void mk_screen2(const char *title, const char *sub)
{
    if (s_scr) { lv_obj_delete_async(s_scr); s_scr = NULL; }
    widgets_drop();
    s_scr = wt_screen(s_parent, title, NULL);
    wt_chrome_head(s_scr);
    lv_obj_add_flag(s_scr, LV_OBJ_FLAG_CLICKABLE);   // see mk_screen
    // The quiz puts its round counter at x=500 on the title's own row, so the
    // title gets 436 rather than the full 704. Without this the Italian and
    // Scandinavian titles ran straight through "spot check 1 of 3" -- and the
    // fit now steps inside the mono ladder the chrome head just set.
    // The whole lane on the 3.5in, where no counter shares the row any more:
    // at 261 px TAP TO ADD RANDOMNESS fell two rungs, to a face smaller than
    // every other title, with the cursor left where the first rung ended.
    wt_title_fit(s_scr, KISS_NARROW ? SX(704) : SX(436));
    lv_obj_t *l = wt_note(s_scr, sub, SX(48), SY(66), SX(704), SY(58));
    lv_obj_set_style_text_color(l, MUT_COL, 0);
}

static lv_obj_t *mk_lbl(const char *txt, int x, int y, const lv_font_t *f, lv_color_t col)
{
    return wt_lbl(s_scr, txt, x, y, f, col);
}

// An explainer paragraph: reads at the big font when the copy is short enough
// to fit in w x h, drops to the small one when a translation is longer. Width
// is set so the hard newlines written for the small font can never run off the
// edge at the big one.
static lv_obj_t *mk_body(const char *txt, int x, int y, int w, int h, lv_color_t col)
{
    lv_obj_t *l = wt_lbl(s_scr, txt, x, y, wt_body_font(txt, w, h), col);
    lv_obj_set_width(l, w);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    return l;
}

// How many words the keyboard collects. In cards mode it stops one short of
// s_count: the last word is picked from the checksum candidates, never typed.
// s_count itself stays 12/24 the whole flow, because the reveal pager, the
// quiz and the entropy paths all read it as the seed length. Any future
// consumer of "how many words does the keyboard take" belongs here.
static int entry_target(void) { return s_cards ? s_count - 1 : s_count; }

// join s_w[0..s_nw) into a mnemonic string
static void join_words(char *out, size_t out_len)
{
    size_t o = 0;
    for (int i = 0; i < s_nw && o + 12 < out_len; i++) {
        if (i) out[o++] = ' ';
        o += (size_t)snprintf(out + o, out_len - o, "%s", s_w[i]);
    }
    out[o] = 0;
}

// small deterministic-enough RNG for quiz layout (NOT for entropy!)
static uint32_t ui_rand(void)
{
#ifdef KISS_SIM_WALK
    static uint32_t x = 7;                 // scripted taps need fixed layouts
#else
    static uint32_t x;
    if (!x) x = lv_tick_get() | 1;
#endif
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return x;
}

// ---- store + hand over to the login ----
static void store_and_finish(void)
{
    // A typed restore is somebody else's draw, and the statistical rules have
    // no business judging it: a real wallet whose words happen to cluster or
    // repeat must still come back. The two that say the set carries NOTHING are
    // a different claim -- "abandon" x11 is on every BIP39 page there is, and a
    // device that takes it is a device holding a wallet anyone on earth can
    // spend from. Those two refuse here (kiss_cards_q.h, WC_F_DEGEN).
    //
    // Judged here rather than in kiss_seed_stage on purpose. Staging and
    // validating are also what the storage read back paths run, and a gate down
    // there would refuse a seed the device ALREADY HOLDS -- locking the owner
    // out of their own wallet at unlock, which is the opposite of the harm this
    // is for. Refusing to TAKE a seed and refusing to OPEN one are not the same
    // act. kiss_seed_degenerate() carries the same rule for the QR and KEF
    // doors; this path judges for itself so the indices are the owner's typed
    // words rather than a round trip through entropy.
    if (s_restore && !s_cards && !s_verify) {
        unsigned n = 0;
        for (int i = 0; i < s_nw && n < 24; i++) {
            int k = kiss_lastword_index(s_w[i]);
            if (k < 0) { n = 0; break; }   // unreachable: every word came off the grid
            s_cidx[n++] = (uint16_t)k;
        }
        // Every index is filled so the bars draw the whole phrase, but the last
        // word is not judged: it is the checksum, not one of the owner's
        // choices, which is the same cut the blind draw makes before its own
        // last word joins.
        kiss_cards_judge(s_cidx, n ? n - 1 : 0, &s_cq);
        // The typed door consults the same test-build carve-out the QR and KEF
        // doors do, or a build meant for testing would still refuse the one
        // seed it was built to accept -- on the path an owner actually types.
        char tv[WSEED_MAX_MNEMONIC];
        join_words(tv, sizeof tv);
        const bool tvok = kiss_seed_is_test_vector(tv);
        kiss_wipe(tv, sizeof tv);
        if ((s_cq.flags & WC_F_DEGEN) && !tvok) { check_screen(true); return; }
    }
    char words[WSEED_MAX_MNEMONIC];
    join_words(words, sizeof words);
    // STAGE only: the seed reaches flash after the passphrase-twice + fingerprint
    // ritual (setup login commits it). Abandoning that leaves no half-made wallet.
    int rc = kiss_seed_stage(words);
    kiss_wipe(words, sizeof words);
    if (rc == 0) {
        // Every path that stages a NEW seed says what it made of the draw, so a
        // clean rebuild clears the previous one. Camera and dice write theirs
        // through kiss_setup_entropy before words exist; cards has no entropy
        // call at all, and a restore is somebody else's draw with nothing to
        // say about it.
        //
        // Cards can only be clean by the time it gets here -- like dice, it
        // refuses instead of warning now -- so this writes 0 and nothing else.
        // The nonzero encoding stays in kiss_seed.h and kiss_info.c still reads
        // it: a device that upgrades keeps telling the truth about the seed it
        // already has, which is the whole reason the note is persisted.
        if (s_cards || s_restore)
            kiss_seed_set_entropy_note(WSEED_ENTQ_NONE);
        if (s_cards)        kiss_seed_set_source(WSEED_SRC_CARDS);
        else if (s_restore) kiss_seed_set_source(WSEED_SRC_RESTORE);
        // Typed from a paper: kept with the staging (kiss_seed_mark_typed),
        // for OTHER CODE on the fingerprint screen. Not the stored source
        // tag, a write that can fail and leave an older restore's behind.
        if (s_restore && !s_cards && !s_verify) kiss_seed_mark_typed();
    }
    if (rc != 0) {
        // Words that fail validation are a paper problem, with repairs.
        // Valid words refused for another reason are not, and saying "a
        // word is wrong" would send the owner to a paper that is right.
        // The staging says which it was.
        if (rc == WSEED_ERR_INVALID) check_screen(false);
        else                         stage_fail_screen(rc);
        return;
    }
    void (*cb)(void) = s_done;
    close_all();
    if (cb) cb();
}

// ---- verify an existing backup: type the paper words, confirm they match the
// stored seed WITHOUT revealing it. Reuses the restore keypad; never stages or
// touches the seed. Reached from the wallet's BACKUP screen. ----
static void verify_finish_exit(void)
{
    s_verify = false;
    void (*cb)(void) = s_done;
    close_all();                        // wipes the typed words too
    if (cb) cb();                       // back to the wallet section
}

static void verify_exit_cb(lv_event_t *e)  { (void)e; verify_finish_exit(); }
static void verify_retry_cb(lv_event_t *e) { (void)e; restore_screen(); }

// ---- the second leg: the passphrase ---------------------------------------
//
// The words alone are half a backup. This screen ends by printing the open
// keys' fingerprint and telling the owner to write it down -- and on a wallet
// with a passphrase, the words they just checked cannot reproduce that code by
// themselves. It said so, in its own subtitle: "the passphrase is not part of
// this check", directly above the code it was asking them to trust. The two
// halves of the screen contradicted each other and the half they copy onto
// paper was the unproven one.
//
// So it is asked for, fresh, and the typed words with it have to derive the
// open session's whole key (kiss_session_words_check). The words are the ones
// just typed, not a fresh read of the seed: a card can hold an older wallet
// file this signer sealed, and its paper is not this session's paper. The
// derivation goes beside the live session, so a wrong answer cannot leave the
// device holding keys the owner did not open.
//
// Nothing is stored. The typed words are wiped when this leg ends, and the
// passphrase with the keyboard.
static void verify_ok_screen(void);

static int verify_pass_check(const char *pass, size_t len)
{
    (void)len;
    if (!s_vwords[0] || kiss_session_generation() != s_verify_gen) return -1;
    return kiss_session_words_check(s_vwords, pass) == 0 ? 0 : -1;
}

static void verify_pass_done(void)
{
    verify_words_wipe();
    s_verify_full = true;
    verify_ok_screen();
}

// CANCEL is not a failure. The words matched and that is worth saying; the
// screen simply keeps the subtitle admitting the passphrase was not checked.
static void verify_pass_cancel(void)
{
    verify_words_wipe();
    verify_ok_screen();
}

static void verify_finish(void)
{
    char typed[WSEED_MAX_MNEMONIC], stored[WSEED_MAX_MNEMONIC];
    join_words(typed, sizeof typed);
    const bool loaded = kiss_seed_load(stored, sizeof stored) == 0;
    int mism = loaded ? kiss_seed_diff_word(typed, stored) : -1;
    kiss_wipe(stored, sizeof stored);
    wipe_state();                       // the entered words never linger
    // The stored words name a mismatched word; the open keys decide a match.
    // A card can hold an older wallet file this signer sealed, and its paper
    // matches that file word for word. With no passphrase the typed words
    // are the whole key, so they must derive the open one; with a passphrase
    // the leg below derives from the typed words and the passphrase.
    const bool pp_needed = kiss_rehearse_after_words(kiss_session_decoy()) ==
                           KISS_REHEARSE_NEED_PASSPHRASE;
    bool match = loaded && mism < 0;
    if (match && !pp_needed)
        match = kiss_session_words_check(typed, NULL) == 0;

    if (match) {
        s_verify_ok = true;
        // A wallet with NO passphrase has nothing left to prove -- the words
        // ARE the whole backup, and asking anyway is the unanswerable prompt
        // kiss_rehearse.h exists to stop. Same seam, same answer, both routes.
        //
        // ...and only when there is an identity to compare against. A zeroed
        // fingerprint never verifies (kiss_rehearse_pass_ok), so asking for a
        // passphrase with no keys open is a prompt whose every answer is
        // refused -- the same unanswerable shape kiss_rehearse exists to stop,
        // arrived at from the other side.
        uint8_t held[4];
        kiss_ui_last_fp(held);
        if (s_verify_pass && kiss_fp_known(held) && pp_needed) {
            snprintf(s_vwords, sizeof s_vwords, "%s", typed);
            kiss_wipe(typed, sizeof typed);
            if (s_session_owned)
                kiss_ui_session_verify_pass_open(verify_pass_check,
                                                 verify_pass_done,
                                                 verify_pass_cancel);
            else
                kiss_ui_verify_pass_open(verify_pass_check, verify_pass_done,
                                         verify_pass_cancel);
            return;
        }
        kiss_wipe(typed, sizeof typed);
        verify_ok_screen();
        return;
    }
    kiss_wipe(typed, sizeof typed);

    {
        mk_screen(tr(STR_W_VBAD_T), tr(STR_W_VBAD_S));
        // Only a word that differs from the stored words is named. A seed
        // that could not be read, or words that match a file but not the
        // open keys, have no word to point at.
        if (mism >= 0) {
            char buf[128];   // Cyrillic runs 2 bytes/char: 48 truncated every ru render
            snprintf(buf, sizeof buf, tr(STR_W_VBAD_FMT), mism + 1);
            mk_lbl(buf, SX(48), SY(150), wt_font28(), STOP_COL);
        }
        wt_body_para(s_scr, tr(STR_W_VBAD_B), mism >= 0 ? SY(206) : SY(150));
        // Typing them again is what this screen is for; DONE is the way out.
        wt_arrow_action(s_scr, tr(STR_C_DONE), true, false, WT_EXIT_X,
                        WT_ACTION_Y, SX(140), true, verify_exit_cb, NULL);
        wt_arrow_action(s_scr, tr(STR_W_TYPE_AGAIN_BTN), false, true, WT_ACT_X,
                        WT_ACTION_Y, SX(300), false, verify_retry_cb, NULL);
    }
}

static void verify_ok_screen(void)
{
    {
        // DECIDED: a signer with NO passphrase gets the full verdict and no
        // disclaimer. This read s_verify_full alone, which is only true when
        // the passphrase leg actually RAN -- and that leg is skipped outright
        // when there is no passphrase to check. So a device that has never had
        // one showed "SEED WORDS VERIFIED" under a subtitle reading "the
        // passphrase is not part of this check", disclaiming something the
        // owner does not have and cannot add to the check.
        //
        // kiss_rehearse_after_words is the seam that already knows: VERIFIED
        // means the words alone ARE the whole backup. When they are, and they
        // matched, the backup is fully verified and there is nothing to
        // disclaim. The subtitle survives for the case it was written for --
        // a passphrase in use whose leg was cancelled or not offered.
        const bool pp_needed =
            kiss_rehearse_after_words(kiss_session_decoy()) ==
                KISS_REHEARSE_NEED_PASSPHRASE;
        const bool full = s_verify_full || !pp_needed;
        mk_screen(tr(full ? STR_L_BACKUP_VERIFIED : STR_W_VOK_T),
                  full ? NULL : tr(STR_W_VOK_S));
        mk_lbl(tr_sym(LV_SYMBOL_OK, STR_W_VOK_MATCH), SX(48), SY(150),
               wt_font28(), OK_COL);

        // THIS is where the fingerprint gets written down, and it is the only
        // screen in the product where that instruction can land.
        //
        // The fingerprint is shown three times during setup: the reveal after
        // the passphrase, the warning screen after that, and the home chip
        // forever after. All three come after the words are written and the
        // paper is away. So STR_L_FP_NOTE2 has always asked "not the code you
        // wrote down?" about a code nothing ever told anyone to write down.
        //
        // Here the owner has just read every word off the paper into the
        // keypad. The paper is in their hand and a pen is next to it. Both ways
        // in reach this: the setup rehearsal, and WALLET > VERIFY BACKUP later.
        uint8_t fp[4];
        const bool fp_known = kiss_ui_live_fp(fp);

        // Body height follows: 58 is two lines of font23 and leaves the block
        // below its room. (A real fingerprint of 00000000 exists with
        // probability 2^-32 and costs that owner this one block, which is the
        // safe way to be wrong: never print a fingerprint that might be a
        // zeroed buffer.)
        //
        // With no fingerprint to frame, the freed band takes the relationship
        // this screen just proved instead -- the intro's WORDS -> KEYS
        // diagram, on the intro's own card skeleton -- so the page still has
        // its framed figure and the body is not the only thing on the glass.
        if (!fp_known) {
            lv_obj_t *vcard = wt_card(s_scr, SX(48), SY(208), SX(704), SY(64));
            lv_obj_t *vcol = lv_obj_create(vcard);
            lv_obj_remove_style_all(vcol);
            lv_obj_set_pos(vcol, 0, 0);
            lv_obj_set_size(vcol, SX(704), SY(84));
            lv_obj_set_flex_flow(vcol, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_flex_align(vcol, LV_FLEX_ALIGN_CENTER,
                                  LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_remove_flag(vcol, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(vcol, LV_OBJ_FLAG_SCROLLABLE);
            wt_diagram_verify(vcol);
        }
        // ...and the body does not name a passphrase either. It said "seed
        // words + passphrase restore these keys" on a signer that has no
        // passphrase, which is the same fault as the subtitle above and was
        // reported in the same breath.
        mk_body(tr(pp_needed ? STR_W_VOK_B : STR_W_VOK_B_NP),
                SX(48), fp_known ? SY(196) : SY(296), SX(704),
                fp_known ? SY(58) : WT_CONTENT_BOTTOM - SY(296), MUT_COL);

        if (fp_known) {
            char fpbuf[16];
            snprintf(fpbuf, sizeof fpbuf, "%02X%02X%02X%02X",
                     fp[0], fp[1], fp[2], fp[3]);
            // font23, not font14. FINGERPRINT is a caption an owner READS,
            // not a mark: it names the eight characters under it, and the
            // house rule puts a word somebody reads at 23 or above. It was
            // the smallest thing on a screen whose subject is those eight
            // characters.
            mk_lbl(tr(STR_L_FP_CAP), SX(48), SY(258), wt_font23(), MUT_COL);
            lv_obj_t *f = mk_lbl(fpbuf, SX(48), SY(292), wt_font28(), INK_COL);
            lv_obj_set_style_text_letter_space(f, 4, 0);
            // ONE LINE, so it lands at font28 rather than font23. It used to
            // say "this code names the keys open right now. you will see it
            // again on the home screen." -- two lines defining a word the
            // caption above already uses and that a bitcoin owner has known
            // since their first coordinator. What is worth the room is the
            // CHECK: the coordinator shows this same fingerprint, and a
            // mismatch means the keys are not the ones being watched.
            //
            // INK, matching setup_warn_screen. Not the accent and not WT_OK:
            // in GREEN theme those are the same colour, and the green tick
            // above is already carrying the status.
            mk_body(tr(STR_W_VOK_FP), SX(48), SY(336), SX(704), SY(46), INK_COL);
        }

        // Only the exit in the bar, so it takes the corner.
        wt_arrow_action(s_scr, tr(STR_C_DONE), false, true, WT_BACK_X,
                        WT_ACTION_Y, SX(140), true, verify_exit_cb, NULL);
    }
}

static void verify_start_cb(lv_event_t *e) { (void)e; restore_screen(); }

static void verify_intro_screen(void)
{
    // No subtitle: the trail owns that row, and W_VINTRO_S is the HEADLINE
    // now -- it was always the sentence this page is about, and a headline is
    // where the sentence a page is about goes.
    mk_screen(tr(STR_W_VINTRO_T), NULL);
    // One word, because the two ways in disagree about the parent: setup's
    // rehearsal reaches this, and so does KEYS > PAPER > CHECK MY COPY. BACKUP
    // is true from both.
    wt_trail(s_scr, WT_ICON_KEY, tr(STR_I_TAB_BACKUP), false);

    // THE EXPLAIN CONTRACT, the same one the passphrase intro, the seed
    // explainer and all three [ ? ] pages wear: headline, paragraph, then
    // labelled facts. What it replaces is the shape those screens were all
    // moved off -- a card with a diagram in it and two wt_why_blocks under it,
    // which is the last thing on the device still reading as a different
    // product. The diagram drew WORDS -> KEYS, which is what the headline
    // says, so it goes with the blocks and with the wt_body_font2_head
    // measurement that sized them.
    wt_fact_t facts[3] = {
        { .cap = tr(STR_W_VINTRO_W1_H), .val = tr(STR_W_VINTRO_W2_B),
          .icon = WT_ICON_KEY },
        { .cap = tr(STR_W_VINTRO_W2_H), .val = tr(STR_I_KEF_WARN_S),
          .icon = WT_ICON_SECRET },
        { .cap = tr(STR_G_TECHNICAL), .val = tr(STR_T_SEED_TERM),
          .icon = LV_SYMBOL_LIST },
    };
    wt_explain(s_scr, tr(STR_W_VINTRO_S), tr(STR_W_VINTRO_W1_B), facts, 3);

    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_EXIT_X,
                    WT_ACTION_Y, SX(140), true, verify_exit_cb, NULL);
    wt_arrow_action(s_scr, tr(STR_W_TYPE_MY_WORDS), false, true, WT_ACT_X,
                    WT_ACTION_Y, SX(300), false, verify_start_cb, NULL);
}

// ---- quiz (prove the backup) ----
// Same reset as a wrong answer, but reached deliberately: an offered escape
// hatch back to the words when the person doing the check is not sure. The
// quiz round counter goes to zero so they start over, since answering any
// previous rounds correctly before doubting the paper does not prove them
// against the paper they now want to re-read.
static void words_go_again_cb(lv_event_t *e)
{
    (void)e;
    s_quiz_round = 0;
    s_wpage = 0;
    words_screen();
}

// SKIP, for a seed that will never hold real bitcoin: a test seed, a demo, a
// bench board. It costs nothing the device tracks, because passing the quiz
// never marked the paper as checked either -- only the full check after the
// passphrase does, and until then SETTINGS says NEVER CHECKED either way. The
// gate says what the skip is for and what it is not, and the safe way out is
// the accented one.
static void quiz_skip_back_cb(lv_event_t *e)
{
    (void)e;
    quiz_screen();
}

static void quiz_skip_go_cb(lv_event_t *e)
{
    (void)e;
    s_quiz_round = 0;
    store_and_finish();
}

static void quiz_skip_screen(void)
{
    mk_screen(tr(STR_W_SKIP_T), NULL);
    wt_gate_t g = {
        .mark     = LV_SYMBOL_WARNING,
        .sentence = tr(STR_W_SKIP_SENT),
        .para     = tr(STR_W_SKIP_B),
        .surv     = tr(STR_W_SKIP_SURV),
        .goes     = tr(STR_W_SKIP_GOES),
        .stop     = false,
    };
    wt_gate(s_scr, &g);
    wt_arrow_action(s_scr, tr(STR_W_SKIP_BACK), true, true, WT_ACT_X,
                    WT_ACTION_Y, SX(380), false, quiz_skip_back_cb, NULL);
    wt_arrow_action(s_scr, tr(STR_W_SKIP_GO), false, false, SX(452),
                    WT_ACTION_Y, SX(300), true, quiz_skip_go_cb, NULL);
}

static void quiz_skip_cb(lv_event_t *e)
{
    (void)e;
    quiz_skip_screen();
}

static void quiz_pick_cb(lv_event_t *e)
{
    int slot = (int)(intptr_t)lv_event_get_user_data(e);
    if (slot != s_quiz_correct) {           // wrong: look at the paper again
        s_quiz_round = 0;
        s_wpage = 0;                        // re-read from word 1, not mid-seed
        words_screen();
        return;
    }
    if (++s_quiz_round >= QUIZ_ROUNDS) {
        store_and_finish();
        return;
    }
    quiz_screen();
}

static void quiz_screen(void)
{
    char buf[96];   // translated prompt, 3 bytes/char worst
#ifdef KISS_SIM_WALK
    s_quiz_pos = (s_quiz_round * 5) % s_count;   // fixed for scripted taps
    s_quiz_correct = s_quiz_round;               // round 0 -> answer 0, etc.
#else
    // One word from each THIRD of the list, not three uniform draws. Uniform
    // with only a no-repeat guard let #6, #7 and #8 come up together, and a
    // bench run got exactly that: three words from one corner of the paper,
    // which checks that corner and says nothing about the rest. Banding
    // guarantees the three questions reach the top, middle and bottom of what
    // the owner wrote, and it is still random inside each band.
    //
    // The BAND order is shuffled too, so the questions do not march 1..12 down
    // the page and let someone read ahead. Bands are [lo, hi) over s_count, so
    // this holds for 12 and 24 alike; QUIZ_ROUNDS is 3 and s_count is never
    // below it, so every band is non-empty.
    if (s_quiz_round == 0) {
        for (int i = 0; i < QUIZ_ROUNDS; i++) s_quiz_band[i] = i;
        for (int i = QUIZ_ROUNDS - 1; i > 0; i--) {      // Fisher-Yates
            int j = (int)(ui_rand() % (uint32_t)(i + 1));
            int t = s_quiz_band[i]; s_quiz_band[i] = s_quiz_band[j]; s_quiz_band[j] = t;
        }
    }
    //
    // Inside its band, a round asks a seed word with a look alike twin when
    // the band has one (kiss_lookalike.h): those are the words where a pen
    // slip leaves another list word on the paper, which the checksum misses
    // 1 time in 16 on 12 words. Most bands have one; a band with none asks
    // any word.
    {
        const int b  = s_quiz_band[s_quiz_round];
        const int lo = b * s_count / QUIZ_ROUNDS;
        const int hi = (b + 1) * s_count / QUIZ_ROUNDS;
        int risky[24], nr = 0;
        for (int p = lo; p < hi; p++)
            if (kiss_lookalike_twins(s_w[p], NULL, 0) > 0) risky[nr++] = p;
        s_quiz_pos = nr ? risky[ui_rand() % (uint32_t)nr]
                        : lo + (int)(ui_rand() % (uint32_t)(hi - lo));
    }
    s_quiz_correct = (int)(ui_rand() % 4);
#endif
    s_quiz_asked[s_quiz_round] = s_quiz_pos;
    mk_screen2(tr(STR_W_PROVE_T), tr(STR_W_PROVE_S));
    // 146, not 120: the subtitle is two readable lines now and bottomed at 124,
    // so the question was overlapping it by 4px.
    snprintf(buf, sizeof buf, tr(STR_W_WHICH_FMT), s_quiz_pos + 1);
    mk_lbl(buf, SX(48), SY(146), wt_font28(), INK_COL);

    // The wrong answers are the asked word's twins first, in a random order,
    // so a paper that says "ankle" where the seed word is "angle" picks the
    // twin it wrote and goes back to the words. Random list words fill the
    // rest, never the right word and never one already on the screen.
    const char *tw[8];
    int nt = kiss_lookalike_twins(s_w[s_quiz_pos], tw, 8);
    if (nt > 8) nt = 8;
    for (int i = nt - 1; i > 0; i--) {                  // Fisher-Yates
        int j = (int)(ui_rand() % (uint32_t)(i + 1));
        const char *t = tw[i]; tw[i] = tw[j]; tw[j] = t;
    }
    const char *shown[4] = {0};
    int ti = 0;
    for (int i = 0; i < 4; i++) {
        const char *w = s_w[s_quiz_pos];
        if (i != s_quiz_correct) {
            if (ti < nt) {
                w = tw[ti++];
            } else {                        // decoy from the wordlist
                // From a random place in the list, the first word that is
                // not the right one and not already shown: at most three are
                // ruled out, so this always ends on a fresh word.
                const char *d = NULL;
                const uint32_t at = ui_rand() % 2048u;
                for (uint32_t j = 0; j < 2048u; j++) {
                    d = kiss_lastword_word((uint16_t)((at + j) % 2048u));
                    bool clash = !d || strcmp(d, s_w[s_quiz_pos]) == 0;
                    for (int k = 0; k < i && !clash; k++)
                        clash = shown[k] && strcmp(d, shown[k]) == 0;
                    if (!clash) break;
                    d = NULL;
                }
                w = d ? d : "static";
            }
        }
        shown[i] = w;
        lv_obj_t *q = wt_word_action(s_scr, NULL, w, true, WT_INK, false,
                                     quiz_pick_cb, (void *)(intptr_t)i);
        lv_obj_set_pos(q, SX(48) + (i % 2) * SX(380), SY(214) + (i / 2) * SY(80));
    }

    // Progress as dots, not as text. Per SWEEP-01 edit 3: three 10px dots
    // under the title, WT_OK when the round has been passed and WT_EDGE when
    // not. The title already names the check, so the dots are the only counter.
    for (int i = 0; i < QUIZ_ROUNDS; i++) {
        lv_obj_t *dot = lv_obj_create(s_scr);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, SX(10), SX(10));
        // 125 on the 3.5in, under the question's own line box: the scaled 117
        // sat 2 px under its baseline and read as part of the sentence.
        lv_obj_set_pos(dot, SX(48) + i * SX(18), KISS_NARROW ? 125 : SY(176));
        lv_obj_set_style_radius(dot, SX(5), 0);
        lv_obj_set_style_bg_color(dot, i < s_quiz_round ? WT_OK : WT_EDGE, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    }
    // The bottom 180px was empty, per SWEEP-01. A wrong answer already means
    // the paper is wrong, but there was no way back to the words without
    // leaving setup. This action takes s_wpage back to 0 and reopens the words
    // screen, same as the wrong-answer path but reached deliberately.
    wt_arrow_action(s_scr, tr(STR_W_QUIZ_SHOW_AGAIN), true, false, SX(48),
                    WT_ACTION_Y, SX(300), false, words_go_again_cb, NULL);
    wt_arrow_action(s_scr, tr(STR_W_QUIZ_SKIP), false, false, SX(592),
                    WT_ACTION_Y, SX(160), true, quiz_skip_cb, NULL);
}

// ---- words on screen (the backup moment) ----
static void words_go_cb(lv_event_t *e)
{
    (void)e;
    s_quiz_round = 0;
    quiz_screen();
}

// This is the screen where the words get copied onto paper, and it rendered
// them at font14 -- the smallest type on the device, on the one screen where a
// misread character loses the wallet. Now font28, which means 24 words no
// longer fit beside the PAPER ONLY warning, so they page: 12 per page, 2
// columns of 6 at a 40px pitch from y=104, last row bottoming at 341 with the
// warning at 352.
//
// Paging changes one thing on purpose: I WROTE THEM DOWN appears only on the
// LAST page. Previously all 24 were on screen at once, so the button meant
// "I copied all of them"; with pages it would otherwise be reachable having
// seen half. NEXT comes first, the claim comes after.
#define WORDS_PER_PAGE 12

static void words_page_cb(lv_event_t *e)
{
    s_wpage += (int)(intptr_t)lv_event_get_user_data(e);
    words_screen();
}

// The centred column an explainer's aside band draws into. Two asides want the
// identical scaffold, and kiss_info.c already keeps its own copy of it; a
// third hand placed one is how the shapes start disagreeing.
static lv_obj_t *aside_col(lv_obj_t *p, int x, int y, int w)
{
    lv_obj_t *col = lv_obj_create(p);
    lv_obj_remove_style_all(col);
    lv_obj_set_pos(col, x, y);
    lv_obj_set_width(col, w);
    lv_obj_set_height(col, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(col, SY(8), 0);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);
    return col;
}

// The checksum, drawn: the owner's own first word beside the number the list
// gives it, then the arithmetic that decides the last one. Shared by the cards
// path's full screen and the words screen's "?" card, because two copies of an
// equation is how a product ends up telling two stories about the same rule.
//
// Numerals and glyphs, so it is the same width in every locale and needs no
// translation at all.
static void cksum_diagram(lv_obj_t *col)
{
    char n1[16], okw[16];   // 16: device gcc sizes %d for a full int
    snprintf(n1, sizeof n1, "%d", s_count - 1);
    // Two spaces on the 3.5in, the icon text rule: at one, the tick's arm
    // ended 4 px from the 1 and the pair read as a single glyph.
    snprintf(okw, sizeof okw, KISS_NARROW ? "%s  1" : "%s 1", LV_SYMBOL_OK);

    // The premise, and until this row nothing in any flow had shown one: the
    // words ARE numbers. On the cards path it is checkable against the deck in
    // the owner's hand; on a generated seed it is the same claim about a word
    // they are looking at.
    int i0 = kiss_lastword_index(s_w[0]);
    if (i0 >= 0) {
        char num[16];
        snprintf(num, sizeof num, "%d", i0);
        lv_obj_t *r0 = wt_diagram_row(col);
        wt_chip(r0, s_w[0], false);
        wt_diagram_op(r0, "=");
        wt_chip(r0, num, false);
    }

    lv_obj_t *r1 = wt_diagram_row(col);
    wt_chip(r1, n1, false);
    wt_diagram_op(r1, "+");
    wt_chip(r1, okw, true);
    wt_diagram_op(r1, LV_SYMBOL_RIGHT);
    wt_chip(r1, LV_SYMBOL_OK, true);

    // The check itself, drawn in the only notation that needs no translation:
    // the LAST word's eleven bits, with the ones that are the check in WARN.
    //
    // Every word is eleven bits of a single number, and the last word is where
    // the seam is: seven bits of the owner's own randomness and four bits that
    // are arithmetic over the other eleven words (eight over twenty three).
    // That is the whole claim of this card -- "your last word is math, not
    // chance" -- and until now it was only ever asserted. A reader can count
    // the amber cells.
    //
    // It costs nothing to show. The words are already on the screen behind this
    // card; the bits of one of them reveal nothing the reader is not looking
    // at. The offline checker page draws the same figure for all 24 words
    // (docs/verify.html), so a doubter who opens it meets a picture they have
    // already seen here.
    int last = kiss_lastword_index(s_w[s_count - 1]);
    if (last >= 0) {
        const int cs = s_count == 24 ? 8 : 4;   // 264 - 256, or 132 - 128
        lv_obj_t *r2 = wt_diagram_row(col);

        // Two groups with a "+" between them, not one strip of eleven. An
        // unbroken strip is a barcode: it says "here are some bits" and stops.
        // Split, it says the thing the card is for -- the last word is PART
        // yours and PART arithmetic -- and it says it before a word is read,
        // to someone who cannot read the words at all.
        //
        // The check group then takes the same tick row 1 gives the check, so
        // which half is which is answered on the screen instead of by the
        // colour, which four accents are free to change.
#if KISS_NARROW
        // A cell is an index into the group, never a canvas coordinate: SX(11)
        // is 6 on the 3.5in, which put every check cell 18 px past the end of
        // its own group and left an empty gap after the "+". 6 px cells on an
        // 8 px pitch also read as cells there, where the scaled 4 on 9 read as
        // hairlines.
        const int cp = 8, cw = 6;
#else
        const int cp = 9, cw = SX(7);
#endif
        lv_obj_t *grp[2];
        for (int g = 0; g < 2; g++) {
            int n = g == 0 ? 11 - cs : cs;
            if (g) wt_diagram_op(r2, "+");
            grp[g] = lv_obj_create(r2);
            lv_obj_remove_style_all(grp[g]);
            lv_obj_set_size(grp[g], n * cp - 2, SY(15));
            lv_obj_remove_flag(grp[g], LV_OBJ_FLAG_SCROLLABLE);
        }
        for (int b = 0; b < 11; b++) {
            bool on = (last >> (10 - b)) & 1;
            bool ck = b >= 11 - cs;
            lv_obj_t *cells = grp[ck ? 1 : 0];
            lv_obj_t *c = lv_obj_create(cells);
            lv_obj_remove_style_all(c);
#if KISS_NARROW
            lv_obj_set_pos(c, (ck ? b - (11 - cs) : b) * cp, 0);
#else
            lv_obj_set_pos(c, (ck ? b - (SX(11) - cs) : b) * cp, 0);
#endif
            lv_obj_set_size(c, cw, SY(15));
            lv_obj_set_style_radius(c, 1, 0);
            // An UNSET check bit still has to read as a check bit, or the
            // group only appears when its bits happen to be ones -- here that
            // is one cell in four, which says nothing.
            //
            // docs/verify.html's off-amber is #2a2418 and that is right for a
            // browser, where the cell is as wide as the reader wants and sits
            // on #1a2130. In a 7px cell at arm's length it disappeared: the
            // rendered frame showed three of the last four cells as ordinary
            // dark, so the seam the card is ABOUT was invisible unless the
            // check bits happened to be set. Lifted until the group reads as a
            // group at size, which is the only test that matters here.
            lv_color_t col_on  = ck ? WT_WARN : wt_accent();
            lv_color_t col_off = ck ? lv_color_hex(0x5A4218) : WT_DIV;
            lv_obj_set_style_bg_color(c, on ? col_on : col_off, 0);
            lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
            lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
        }
        // The checksum VERDICT, which had no colour of its own and would have
        // taken the accent silently now that operators are themed. It is a
        // tick, so it is WT_OK and not a theme colour.
        lv_obj_t *ck = wt_diagram_op(r2, LV_SYMBOL_OK);
        lv_obj_remove_flag(ck, WT_FLAG_ACCENT);
        lv_obj_set_style_text_color(ck, WT_OK, 0);
        wt_diagram_op(r2, "=");
        wt_chip(r2, s_w[s_count - 1], false);
    }
}

static int aside_cksum(lv_obj_t *p, int x, int y, int w)
{
    lv_obj_t *col = aside_col(p, x, y, w);
    cksum_diagram(col);
    lv_obj_update_layout(col);
    return lv_obj_get_height(col);
}

// One mark per claim: the check passing, and the check failing.
static const char *const CKSUM_ICONS[] = { LV_SYMBOL_OK, LV_SYMBOL_WARNING };

// The "?" on the words screen. A newcomer copying twelve words has no reason to
// believe a miscopied one will ever be noticed, and that belief is what decides
// how carefully they write. The last word is a check on the other eleven, so a
// typo cannot silently open a different wallet -- and the whole lesson was
// already written, translated into 21 locales and shown to nobody outside the
// BLIND DRAW path, which is the one path a newcomer never takes.
//
// An overlay rather than a step in the flow: the words screen bottoms its grid
// at 344 against a paper warning at 352, so there is no band to put this in,
// and a screen between the words and the quiz would interrupt the copying it
// exists to improve.
static void words_help_cb(lv_event_t *e)
{
    (void)e;
    // Composed rather than a new string: WT_GRID_ICONS reads `TERM: definition`
    // per line, and the four keys it needs already ship in every locale. 768
    // matches the other composed body on the device (kiss_info.c).
    char body[768];
    snprintf(body, sizeof body, "%s: %s\n%s: %s",
             tr(STR_W_CKSUM_W1_H), tr(STR_W_CKSUM_W1_B),
             tr(STR_W_CKSUM_W2_H), tr(STR_W_CKSUM_W2_B));
    wt_explain_t x = {
        .title  = tr(STR_W_CKSUM_T),
        .sub    = tr(STR_W_CKSUM_S),
        .icon   = LV_SYMBOL_OK,
        .body   = body,
        .ok_txt = tr(STR_C_OK),
        .mode   = WT_GRID_ICONS,
        .icons  = CKSUM_ICONS,
        .icons_count = sizeof CKSUM_ICONS / sizeof CKSUM_ICONS[0],
        .aside  = aside_cksum,
    };
    wt_explain_open(s_scr, &x);
}

static void words_screen(void)
{
    const int pages = (s_count + WORDS_PER_PAGE - 1) / WORDS_PER_PAGE;
    if (s_wpage < 0) s_wpage = 0;
    if (s_wpage >= pages) s_wpage = pages - 1;

    mk_screen(tr(STR_W_WRITE_T), tr(STR_W_WRITE_S));
    // The "?" takes the right end of the title's own row, so the title gets 650
    // rather than the full 704 -- the same arrangement the quiz uses for its
    // round counter, and for the same reason: without it the longer titles run
    // straight through the chip.
    wt_title_fit(s_scr, SX(594));
    wt_help_chip(s_scr, SX(722), SY(24), MUT_COL, words_help_cb, NULL);

    // The verdict belongs HERE. The checksum held the only tick in the flow, on
    // an explainer most owners never open, while the screen everyone copies
    // from showed no verdict at all -- so the one place the fact matters was
    // the one place it was missing. These twelve add up; say so where they are
    // being read off the glass, and let the "?" beside it explain why.
    lv_obj_t *okc = wt_state_chip(s_scr, tr(STR_W_WRITE_OK), WT_OK);
    lv_obj_update_layout(okc);
    // 13 on the 3.5in, centred on the "?" beside it: at the scaled 20 the chip
    // hung below the title row and ended 4 px over the subtitle it spans.
    lv_obj_set_pos(okc, SX(706) - lv_obj_get_width(okc), KISS_NARROW ? 13 : SY(30));
#if KISS_NARROW
    // ...and on that line the title ends before the chip does begin. The lane
    // above was sized against the "?" alone, and a translated chip is wider
    // than MATCHES: ZAPIŠITE OVE RIJEČI ran its cursor into "slaže se". The
    // title re-fits to what the chip leaves, the block after it included.
    {
        lv_obj_t *t = wt_screen_title(s_scr);
        if (t) {
            lv_point_t ts;
            lv_text_get_size(&ts, lv_label_get_text(t),
                             lv_obj_get_style_text_font(t, 0),
                             lv_obj_get_style_text_letter_space(t, 0), 0,
                             LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            const int room = SX(706) - lv_obj_get_width(okc) - SX(48) - SX(32);
            if (ts.x > room) wt_title_fit(s_scr, room);
        }
    }
#endif

    const int first = s_wpage * WORDS_PER_PAGE;
    int on = s_count - first;
    if (on > WORDS_PER_PAGE) on = WORDS_PER_PAGE;
    const int rows = (on + 1) / 2;
    for (int k = 0; k < on; k++) {
        char buf[32];
        snprintf(buf, sizeof buf, "%2d. %.11s", first + k + 1, s_w[first + k]);
#if KISS_NARROW
        // 68 on a 25 pitch: the scaled 69 on 26 left the paper line under the
        // grid ending 2 px inside the band. Six rows now end at 215.
        mk_lbl(buf, SX(48) + (k / rows) * SX(352), 68 + (k % rows) * 25,
               wt_font28(), INK_COL);
#else
        mk_lbl(buf, SX(48) + (k / rows) * SX(352), SY(104) + (k % rows) * SY(40),
               wt_font28(), INK_COL);
#endif
    }
    // the one rule that matters while they are copying: loud, under the grid,
    // not buried at the end of the subtitle
    //
    // STR_I_WORDS_S, the SAME sentence the reveal gate in SETTINGS shows. This
    // was W_PAPER_ONLY -- "paper only. never type or photograph." -- a third
    // wording of one rule, on the third screen that gives it. Two negations
    // and no instruction, against "on paper, in order" which says what to do
    // and adds the part that matters while somebody is copying twelve words.
    lv_obj_t *po = mk_lbl(tr(STR_I_WORDS_S), SX(48), KISS_NARROW ? 224 : SY(352),
                          wt_body_font(tr(STR_I_WORDS_S), SX(700), SY(40)),
                          wt_ink_for(WARN_COL));
    lv_obj_set_width(po, SX(700));
    lv_label_set_long_mode(po, LV_LABEL_LONG_WRAP);

    if (pages > 1 && s_wpage > 0)
        wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(48), WT_ACTION_Y,
                        SX(160), false, words_page_cb, (void *)(intptr_t)-1);
    // There was no way OUT of this screen: BACK only pages between halves of
    // the word list, so someone who picked the wrong length, or who simply has
    // no paper to hand, could only go forward or pull the power. CANCEL is the
    // exit, and it sits on the first page only -- the pager owns that slot on
    // later ones, and cancelling from page 1 is a step away rather than a
    // neighbour of the button that claims the words are copied.
    //
    // Deliberately NOT a "back one step": that would regenerate the seed, and
    // anyone who had already copied page 1 onto paper would be holding words
    // for a wallet that no longer exists, with nothing on screen to say so.
    // Nothing is staged yet at this point (kiss_seed_stage runs after the
    // quiz), so leaving here stores nothing and destroys nothing.
    if (s_wpage == 0)
        wt_arrow_action(s_scr, tr(STR_C_CANCEL), true, false, SX(48), WT_ACTION_Y,
                        SX(160), false, cancel_cb, NULL);
    if (s_wpage < pages - 1)
        wt_arrow_action(s_scr, tr(STR_R_NEXT), false, true, SX(430), WT_ACTION_Y,
                        SX(322), true, words_page_cb, (void *)(intptr_t)1);
    else
        wt_arrow_action(s_scr, tr(STR_W_WROTE), false, true, SX(430), WT_ACTION_Y,
                        SX(322), true, words_go_cb, NULL);
    // After the actions, never before: the first control on the row summons
    // the opaque action bar (action_bar_ensure), which swallowed this counter
    // on page one, where nothing preceded it. Page two only ever looked right
    // because BACK was built first there.
    if (pages > 1) {
        char cnt[40];   // large enough for conservative compiler range analysis
        snprintf(cnt, sizeof cnt, "%d-%d / %d", first + 1, first + on, s_count);
#if KISS_NARROW
        // Centred on the row's own line: the scaled 277 sat the counter 5 px
        // above the baselines of the actions either side of it.
        mk_lbl(cnt, SX(232),
               WT_ACTION_Y + (WT_ACTION_H - lv_font_get_line_height(wt_font23())) / 2,
               wt_font23(), MUT_COL);
#else
        mk_lbl(cnt, SX(232), SY(416), wt_font23(), MUT_COL);
#endif
    }
}

// ---- entropy (NEW path) ----
// The verdict the dice judge reached about the rolls behind the NEXT call to
// kiss_setup_entropy. Camera and taps leave it 0, which is what clears a
// previous device's worth of warning when a seed is rebuilt honestly.
static int s_ent_note;
void kiss_setup_entropy_note(int v) { s_ent_note = v; }

// The words from the entropy, into s_w, with where they came from recorded.
// 0 when the words exist. Split from kiss_setup_entropy so the tap path can
// show its receipt before the words; every other path goes straight to them.
static int words_load(const uint8_t *entropy, unsigned len)
{
    if (!s_scr || s_restore || !entropy || (len != 16 && len != 32))
        return -1;
    char words[WSEED_MAX_MNEMONIC];
    unsigned need = s_count == 24 ? 32 : 16;
    if (len < need)
        return -1;
    if (kiss_seed_from_entropy(entropy, need, words, sizeof words) != 0)
        return -1;
    // Every seed creating path funnels through here, so this is the one place
    // that can promise the note describes the seed the owner actually has.
    kiss_seed_set_entropy_note(s_ent_note);
    s_ent_note = 0;
    // Where the draw came from, beside what the device thought of it. s_dice is
    // still set here: this is the one funnel both machine paths use, and it runs
    // before the words screen exists.
    kiss_seed_set_source(!s_dice ? WSEED_SRC_MIX
                                 : s_base == 2 ? WSEED_SRC_COIN : WSEED_SRC_DICE);
    // split into the word array for the reveal grid + quiz
    s_nw = 0;
    const char *p = words;
    while (*p && s_nw < 24) {
        int n = 0;
        while (p[n] && p[n] != ' ' && n < 11) n++;
        memcpy(s_w[s_nw], p, (size_t)n);
        s_w[s_nw][n] = 0;
        s_nw++;
        p += n;
        while (*p == ' ') p++;
    }
    // wally_bzero, not memset: `words` is dead after this line, so a compiler
    // is free to drop a plain memset and leave a mnemonic on the stack. The rest
    // of this file already reaches for the same primitive.
    kiss_wipe(words, sizeof words);
    s_wpage = 0;
    return 0;
}

void kiss_setup_entropy(const uint8_t *entropy, unsigned len)
{
    if (words_load(entropy, len) == 0)
        words_screen();
}

// ---- source 3: the tap screen (see docs/specs/tap-entropy.md) ----
// One card, centred, that IS the tap target: nothing to aim at, no missed
// touch. The bar counts events that happened -- one segment per counted tap --
// rather than scoring their quality, because a quality score is a claim the
// code cannot prove and is exactly the false assurance the Coldcard postmortem
// warns about. The camera's two sources were captured on the previous screen
// and wait in the statics below until the last tap folds all three.
#if KISS_NARROW
// The 3.5in card takes the whole lane and ends at 242. Scaled, it was 360 wide
// and ran to 259, through the band, while the bit strip was placed 43 px under
// its bottom edge and 384 px wide in a 324 lane, so it never drew. On the full
// lane the 64 segments are 3 px instead of 2, the strip fits under the note,
// and the target the owner taps 64 times is 62 px wider.
#define TAP_CARD_X   SX(48)
#define TAP_CARD_Y   86
#define TAP_CARD_W   SX(704)
#define TAP_CARD_H   156
#define TAP_CAP_Y     12
#define TAP_SEG_Y     40
#define TAP_SEG_H     16
#define TAP_CNT_Y     66
#define TAP_NOTE_Y    98
#else
#define TAP_CARD_X   SX(100)
#define TAP_CARD_Y   SY(130)
#define TAP_CARD_W   SX(600)
#define TAP_CARD_H   SY(260)
#define TAP_CAP_Y    SY(16)
#define TAP_SEG_Y    SY(62)
#define TAP_SEG_H    SY(26)
#define TAP_CNT_Y   SY(108)
#define TAP_NOTE_Y  SY(168)
#endif
#define TAP_SEG_GAP    3

static uint8_t s_cam_chain[32];   // source 1: the camera frame fold, frozen
static uint8_t s_cam_trng[32];    // source 2: the chip read at capture
static bool    s_cam_have;        // false when the camera failed: cam stays 0

#define TAP_BITS_Y    (KISS_NARROW ? 138 : 216)   // under the note, clear of the card's bottom edge
#define TAP_BITS_N     64
#define TAP_BITS_P      6   // same 5px cell and 1px gap as the dice strip

static lv_obj_t *s_tap_segs[WTAP_TARGET];
static lv_obj_t *s_tap_bits[TAP_BITS_N];
static lv_obj_t *s_tap_count;
static lv_obj_t *s_tap_card;

// The clock the tap timing is read from. Three cases, because there are three
// kinds of caller and only one of them is a person on the device.
//
// The scripted walk needs a clock that is monotonic by construction, or the
// debounce eats its taps -- it is not collecting entropy, it is photographing
// screens.
//
// The interactive simulator IS driven by a person, so its taps carry the thing
// this screen is for. It gets a real clock. But be honest about what that
// clock is: a host has no cycle counter to read, and lv_tick_get is
// milliseconds. Human tap jitter is tens of milliseconds so the timing still
// carries entropy, the resolution is simply coarser than the device's -- which
// is one of several reasons a browser tab is not where a key worth keeping
// should be made.
static void tap_clock(uint64_t *us, uint32_t *cyc)
{
#if defined(ESP_PLATFORM)
    *us = (uint64_t)esp_timer_get_time();
    *cyc = esp_cpu_get_cycle_count();
#elif defined(KISS_SIM_WALK)
    static uint64_t t;
    t += WTAP_DEBOUNCE_US + 1000;
    *us = t;
    *cyc = ui_rand();
#else
    *us = (uint64_t)lv_tick_get() * 1000;
    kiss_trng_fill((uint8_t *)cyc, sizeof *cyc);
#endif
}

// Source 2, for when the camera never ran. This one splits on the PLATFORM and
// not on any simulator macro, deliberately: kiss_trng_fill is the seam both
// host builds already resolve correctly on their own. The walk links
// sim_main.c's fake, a deterministic splitmix, so its frames stay pinned; the
// interactive simulator links the real main/kiss_crypto.c, whose host branch
// reads /dev/urandom -- which under Emscripten is crypto.getRandomValues. A
// KISS_SIM_WALK guard here would have thrown the second one away.
static void tap_fill_trng(uint8_t *b, size_t n)
{
#ifdef ESP_PLATFORM
    esp_fill_random(b, n);
#else
    kiss_trng_fill(b, n);
#endif
}

// The seed did not build. All source material is already wiped by the time we
// know, so the only way on is a fresh collection: rebuild the entropy screen.
static void ent_retry_cb(lv_event_t *e) { (void)e; entropy_screen(); }

// The only place a seed comes into existence: the chains in, words out, and
// every intermediate wiped on the way through.
static void tap_done_cb(lv_timer_t *t)
{
    lv_timer_delete(t);
    uint8_t cam[32], trng[32], taps[32], jit[32], seed[32];
    // A dead lens costs a source, not the wallet: jitter takes the camera's
    // slot rather than standing in for the chip, because reading the chip twice
    // would put both halves on one circuit and that circuit going quiet is the
    // exact failure the fold exists to survive. Timing jitter is the one
    // physical source on this board outside it (kiss_crypto.h) and needs nobody
    // present, which is why the SD device key has always used it.
    if (s_cam_have) {
        memcpy(cam, s_cam_chain, 32);
        memcpy(trng, s_cam_trng, 32);
    } else {
        memset(cam, 0, 32);
        tap_fill_trng(trng, 32);
    }
    // Source 2 has to prove where it came from, and this is the only check that
    // can: esp_fill_random hands back bytes and reports success whether or not
    // a noise source is behind it, so quality is unmeasurable and provenance is
    // the whole question (kiss_crypto.h). kiss_seed_sd.c has refused on this
    // since the device key existed; the seed -- the one piece of key material
    // the owner cannot rotate -- was the one path still taking it on trust.
    //
    // One check covers both reads of the chip, the one at capture
    // (camera_spike.c) and tap_fill_trng's above, because the flag is a latch
    // set once at boot and never cleared: false here means false there too. The
    // fills above it are wiped unread, since && stops before the fold sees them.
    //
    // A refusal, not a warning, and deliberately not softened into "two sources
    // instead of three". A dead lens loses a source the fold was built to
    // survive. A chip whose noise was never switched on is a source that looks
    // exactly like a live one all the way to the words screen, and folding it
    // with the taps would hand back a seed every later check calls valid.
    //
    // Jitter is a leg, not a spare. Live lens folds four; a dead one folds three
    // with jitter in the camera's slot, so it goes in exactly once either way
    // and a zero leg is never folded. It refuses on failure like every other
    // leg rather than being papered over with zeros: kiss_jitter only fails when
    // wally_sha256 does, which no fold downstream would survive either. The
    // screens still say three sources, and that stays true -- they name the ones
    // the owner can see and aim. This one nobody can aim, which is the point.
    int ok = kiss_trng_live() &&
             kiss_jitter(jit) == 0 &&
             kiss_tapent_take(taps) == 0 &&
             (s_cam_have ? kiss_entropy_mix4(cam, trng, taps, jit, seed)
                         : kiss_entropy_mix3(jit, trng, taps, seed)) == 0;
    // The receipt: one tag per source, in the explainer's order (lens, chip,
    // taps, timing) whichever slot the fold put it in, taken from the legs as
    // they went in and before the wipes below. A tag fails only where SHA256
    // does, and so would the fold, so it refuses the same way rather than
    // print a row it could not compute. A dead lens has no leg to tag.
    uint8_t tags[8] = {0};
    const bool lens = s_cam_have;
    ok = ok && (!lens || kiss_entropy_tag(cam, tags) == 0) &&
         kiss_entropy_tag(trng, tags + 2) == 0 &&
         kiss_entropy_tag(taps, tags + 4) == 0 &&
         kiss_entropy_tag(jit, tags + 6) == 0;
    // Every one of these is dead-store territory: last read is the line above,
    // so memset is elidable and wally_bzero is not. Same reasoning as
    // kiss_scan.c's scan_bzero and kiss_seed_sd.c's sd_bzero.
    kiss_wipe(cam, sizeof cam);
    kiss_wipe(trng, sizeof trng);
    kiss_wipe(taps, sizeof taps);
    kiss_wipe(jit, sizeof jit);
    kiss_wipe(s_cam_chain, sizeof s_cam_chain);
    kiss_wipe(s_cam_trng, sizeof s_cam_trng);
    s_cam_have = false;
    kiss_tapent_reset();
    if (ok) {
        if (words_load(seed, 32) == 0)
            rcpt_screen(tags, lens);
    } else {
        // Reachable one way in practice: the chip's noise source is not
        // running. The other legs still cannot fail after a full 64-tap gate
        // (take succeeds, jitter and the fold only fail if SHA256 does, and
        // nothing downstream survives that). Either way the owner is told
        // plainly rather than left on a full bar that does nothing.
        //
        // TRY AGAIN restarts collection, which will not revive a chip that
        // never came up -- and that is the honest outcome. A device that cannot
        // prove where its randomness came from has no business minting a seed,
        // and no wording on this screen should imply otherwise. It stays one
        // screen rather than two because boot switches the source on before any
        // screen the owner can reach (main.c), so this is a guard against a
        // future reorder, and a guard does not earn 21 locales of its own copy.
        ent_fail_screen();
    }
    // The receipt's labels copied the tags, so the one copy left is on the
    // glass and goes with the screen.
    kiss_wipe(tags, sizeof tags);
    kiss_wipe(seed, sizeof seed);
}

static void tap_hit_cb(lv_event_t *e)
{
    (void)e;
    lv_point_t p = {0, 0};
    lv_indev_t *indev = lv_indev_active();
    if (indev) lv_indev_get_point(indev, &p);

    uint64_t us; uint32_t cyc;
    tap_clock(&us, &cyc);
    if (!kiss_tapent_tap(us, cyc, (int16_t)p.x, (int16_t)p.y))
        return;                          // debounced: no light, no count

    unsigned n = kiss_tapent_count();
    if (n >= 1 && n <= WTAP_TARGET && s_tap_segs[n - 1])
        lv_obj_set_style_bg_color(s_tap_segs[n - 1], OK_COL, 0);
    if (s_tap_count) {
        char buf[16];
        snprintf(buf, sizeof buf, "%u / %u", n, (unsigned)WTAP_TARGET);
        lv_label_set_text(s_tap_count, buf);
    }
    // The segments above are a COUNTER -- they fill left to right and say how
    // many taps are left. This is the randomness itself, and the two are
    // different facts: dice shows a tally AND a strip for the same reason.
    // Without it the default method is the only one of the three whose entropy
    // the owner never sees, while a dice owner watches theirs move.
    if (s_tap_bits[0]) {
        uint8_t c[32];
        kiss_tapent_peek(c);
        for (int b = 0; b < TAP_BITS_N; b++)
            lv_obj_set_style_bg_color(s_tap_bits[b],
                                      ((c[b >> 3] >> (7 - (b & 7))) & 1)
                                          ? wt_accent() : WT_DIV, 0);
        kiss_wipe(c, sizeof c);
    }
    if (n >= WTAP_TARGET) {
        lv_obj_remove_flag(s_tap_card, LV_OBJ_FLAG_CLICKABLE);
        // Hold the full bar so completion is seen, not inferred.
        lv_timer_create(tap_done_cb, 400, NULL);
    }
}

// The fold refused. Two call sites (the taps and the dice), one screen, and it
// was a title over a 704px paragraph on both -- BARE, in the exact shape rule 1
// exists to forbid, for its whole life. Nothing ever rendered it: no walk stop
// reaches a refusal, so no gate had an opinion. Same story as whatseed.
//
// The framed subject is the equation the owner was just watching, broken. It is
// the entropy screen's own row -- 1 + 2 + 3, the same inert chips -- ending in
// a STOP cross instead of 12 WORDS, so the screen says what failed in the idiom
// the screen behind it already taught. Costs no string in any locale.
static void ent_fail_screen(void)
{
    mk_screen(tr(STR_W_ENT_FAIL_T), NULL);

    lv_obj_t *card = wt_card(s_scr, SX(48), SY(132), SX(704), SY(56));
    lv_obj_t *col = lv_obj_create(card);
    lv_obj_remove_style_all(col);
    lv_obj_set_pos(col, 0, 0);
    lv_obj_set_size(col, SX(704), SY(56));
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *row = wt_diagram_row(col);
    wt_chip(row, "1", false);
    wt_diagram_op(row, "+");
    wt_chip(row, "2", false);
    wt_diagram_op(row, "+");
    wt_chip(row, "3", false);
    wt_diagram_op(row, LV_SYMBOL_RIGHT);
    // The outcome, in the status colour rather than the accent: this is a
    // refusal, and kisstheme's whole job is keeping those two apart.
    lv_obj_t *no = wt_chip(row, LV_SYMBOL_CLOSE, false);
    lv_obj_set_style_border_color(no, STOP_COL, 0);
    lv_obj_t *nl = lv_obj_get_child(no, 0);
    if (nl) lv_obj_set_style_text_color(nl, STOP_COL, 0);

    // 212..398: the body has one sentence and no longer needs 260px of room.
    mk_body(tr(STR_W_ENT_FAIL_B), SX(48), SY(212), SX(704), WT_CONTENT_BOTTOM - SY(212), INK_COL);
    // One control, and it is the screen's job, so it takes the corner.
    wt_arrow_action(s_scr, tr(STR_C_TRY_AGAIN), false, true, SX(592), WT_ACTION_Y,
                    SX(160), true, ent_retry_cb, NULL);
}

static void tap_screen(void)
{
    kiss_tapent_reset();
    memset(s_tap_segs, 0, sizeof s_tap_segs);
    memset(s_tap_bits, 0, sizeof s_tap_bits);
    s_tap_count = NULL;
    mk_screen2(tr(STR_W_ENT_TAP_T), tr(STR_W_ENT_TAP_S));

    s_tap_card = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_tap_card);
    lv_obj_set_pos(s_tap_card, TAP_CARD_X, TAP_CARD_Y);
    lv_obj_set_size(s_tap_card, TAP_CARD_W, TAP_CARD_H);
    lv_obj_set_style_radius(s_tap_card, SX(10), 0);
    lv_obj_set_style_border_width(s_tap_card, 1, 0);
    lv_obj_set_style_border_color(s_tap_card, WT_EDGE, 0);
    lv_obj_set_style_bg_color(s_tap_card, WT_PANEL, 0);
    lv_obj_set_style_bg_opa(s_tap_card, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_tap_card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_tap_card, LV_OBJ_FLAG_CLICKABLE);
    // CLICKED, not PRESSED: one count per completed down-up, the same event the
    // rest of the app uses. A press dragged off the card never clicks, so a
    // drag counts once, not once per move.
    lv_obj_add_event_cb(s_tap_card, tap_hit_cb, LV_EVENT_CLICKED, NULL);

    wt_lbl(s_tap_card, tr(STR_W_ENT_SRC3_CAP), SX(18), TAP_CAP_Y, wt_font14(), MUT_COL);

    // 64 segments, not a smooth fill: a segment is a countable event, while a
    // continuous bar would imply a measurement of quality we refuse to claim.
    int inner = TAP_CARD_W - 36;
    int sw = (inner - (WTAP_TARGET - 1) * TAP_SEG_GAP) / WTAP_TARGET;
    for (int i = 0; i < WTAP_TARGET; i++) {
        lv_obj_t *seg = lv_obj_create(s_tap_card);
        lv_obj_remove_style_all(seg);
        lv_obj_set_pos(seg, SX(18) + i * (sw + TAP_SEG_GAP), TAP_SEG_Y);
        lv_obj_set_size(seg, sw, TAP_SEG_H);
        lv_obj_set_style_radius(seg, 2, 0);
        lv_obj_set_style_bg_color(seg, WT_EDGE, 0);
        lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
        lv_obj_remove_flag(seg, LV_OBJ_FLAG_CLICKABLE);   // presses hit the card
        lv_obj_remove_flag(seg, LV_OBJ_FLAG_SCROLLABLE);
        s_tap_segs[i] = seg;
    }

    char buf[16];
    snprintf(buf, sizeof buf, "0 / %u", (unsigned)WTAP_TARGET);
    s_tap_count = wt_lbl(s_tap_card, buf, SX(18), TAP_CNT_Y, wt_font_mono28(), INK_COL);
    lv_obj_remove_flag(s_tap_count, LV_OBJ_FLAG_CLICKABLE);

    // The only instruction on the screen, and it was font14 under 92px of empty
    // card. Sized to the room it actually has instead of to the smallest rung.
    lv_obj_t *note = wt_lbl(s_tap_card, tr(STR_W_ENT_TAP_NOTE), SX(18), TAP_NOTE_Y,
                            wt_body_font(tr(STR_W_ENT_TAP_NOTE),
                                         TAP_CARD_W - SX(36), TAP_BITS_Y - TAP_NOTE_Y - SY(6)),
                            MUT_COL);
    lv_obj_set_width(note, TAP_CARD_W - SX(36));
    lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
    lv_obj_remove_flag(note, LV_OBJ_FLAG_CLICKABLE);

    for (int b = 0; b < TAP_BITS_N; b++) {
        lv_obj_t *c = lv_obj_create(s_tap_card);
        lv_obj_remove_style_all(c);
        lv_obj_set_pos(c, SX(18) + b * TAP_BITS_P, TAP_BITS_Y);
        lv_obj_set_size(c, TAP_BITS_P - 1, SY(14));
        lv_obj_set_style_radius(c, 1, 0);
        lv_obj_set_style_bg_color(c, WT_DIV, 0);
        lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_CLICKABLE);   // presses hit the card
        lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
        s_tap_bits[b] = c;
    }

    // CANCEL only. Same rule the words screen documents: no screen without an
    // exit. Nothing is staged here, because the seed does not exist yet.
    wt_arrow_action(s_scr, tr(STR_C_CANCEL), true, false, SX(592), WT_ACTION_Y,
                    SX(160), true, cancel_cb, NULL);
}

#ifdef SIMULATOR
// camera_spike.h is device only, and the sim builds the same screen. It will
// never produce a reason code, but ent_ui_sync's signature is shared.
enum { ENT_R_OK = 0, ENT_R_DARK, ENT_R_STILL };

static void sim_entropy_cb(lv_event_t *e)
{
    (void)e;
    // The sim has no camera: stand in for sources 1 and 2 so the tap screen,
    // which is the same on both builds, can be walked and shot for the docs.
    for (int i = 0; i < 32; i++) {
        s_cam_chain[i] = (uint8_t)(ui_rand() & 0xFF);
        s_cam_trng[i]  = (uint8_t)(ui_rand() & 0xFF);
    }
    s_cam_have = true;
    tap_screen();
}
#else
// The capture happens on the camera task; an LVGL timer collects the hash.
static lv_timer_t *s_ent_tmr;
static void ent_ui_sync(int pct, int reason);   // below; the poll drives it live

static void ent_poll_cb(lv_timer_t *t)
{
    // Reflect live accrual every tick: the SOURCE-1 fill, the readiness dot,
    // the state line, the chips and the action gate all read from this. Without
    // it the meter climbs invisibly and the screen looks frozen until a lucky
    // tap. The reason rides along so a bar that is NOT climbing can say why,
    // which since the light and novelty gates landed is a state a holder can
    // sit in indefinitely.
    ent_ui_sync(camera_entropy_progress(), camera_entropy_reason());

    // Capture freezes sources 1 and 2 into the statics and hands them here.
    // They wait through the tap screen; the mnemonic is not made until the
    // last tap folds all three in tap_done_cb.
    if (camera_entropy_sources(s_cam_chain, s_cam_trng)) {
        lv_timer_delete(t);
        s_ent_tmr = NULL;
        camera_entropy_stop();
        s_cam_have = true;
        tap_screen();
    }
}

static void ent_tap_cb(lv_event_t *e) { (void)e; camera_entropy_tap(); }

// The camera-failure route: no frame fold to carry, so the seed will come from
// the chip TRNG and the taps. s_cam_have stays false, which tap_done_cb reads
// as "cam is all-zero, read a fresh TRNG".
static void tap_only_cb(lv_event_t *e)
{
    (void)e;
    if (s_ent_tmr) { lv_timer_delete(s_ent_tmr); s_ent_tmr = NULL; }
    camera_entropy_stop();
    s_cam_have = false;
    tap_screen();
}

// method_screen, not choose_screen. The three methods are siblings reached from
// one screen, and their back pills went three different places: BLIND DRAW back
// one, this one back TWO (straight past the screen the owner had just used to
// get here), and dice out of setup altogether. Nothing is stored on any of the
// three, so leaving costs the same in each and they now all return to the
// screen they were opened from. Abandoning setup is what the chooser's own
// CANCEL is for.
static void ent_back_cb(lv_event_t *e)
{
    (void)e;
    if (s_ent_tmr) { lv_timer_delete(s_ent_tmr); s_ent_tmr = NULL; }
    camera_entropy_stop();
    method_screen();
}


// The explainer overlay is being torn down: put the camera screen back, with a
// fresh meter. Deferred by one tick, because entropy_screen() replaces the
// screen whose delete event is running right now.
static void ent_mix_reopen_cb(lv_timer_t *t) { lv_timer_delete(t); entropy_screen(); }
static void ent_mix_closed_cb(lv_event_t *e)
{
    (void)e;
    lv_timer_t *t = lv_timer_create(ent_mix_reopen_cb, 1, NULL);
    if (t) lv_timer_set_repeat_count(t, 1);
}
#endif

// One glyph per body line, in order: the lens, the chip, the hand's tap, and
// the dice the fourth line sends an unconvinced reader to (the same LIST glyph
// method_screen puts on the DICE row, so the two marks agree).
//
// The chip is SETTINGS, not CHARGE. A lightning bolt on a Bitcoin device reads
// as the Lightning Network before it reads as "electrical noise", and this
// signer has nothing to do with Lightning -- the same reason fees wear scissors
// here and not a bolt.
static const char *const ENT_MIX_ICONS[] = {
    LV_SYMBOL_IMAGE,
    LV_SYMBOL_SETTINGS,
    LV_SYMBOL_OK,
    LV_SYMBOL_REFRESH,       // the machine's own timing: nothing to aim at
    LV_SYMBOL_LIST,
};

// The "?" on the equation card. This was a hand-built page -- three wt_row_x
// rows at hardcoded y, a takeaway label placed by eye -- and it looked like a
// different device to every other "?" on this one. wt_explain_open IS the
// explainer: title and badge where wt_screen puts them, a body font measured
// against the active locale rather than assumed, a dismiss action, close on a tap
// anywhere. WT_GRID_ICONS takes the body as one `term: definition` per line and
// deals it into a badge grid, which is exactly the shape three named sources
// want and needs no string this file would otherwise have invented.
//
// The camera stops first: the card covers the panel and the preview owns a
// column of it, so a live stream would paint video across the text. BACK
// rebuilds the entropy screen, which restarts the camera on a fresh meter, and
// a fresh meter per visit is what the existing rule already wants.
static void ent_mix_help_cb(lv_event_t *e)
{
    (void)e;
#ifndef SIMULATOR
    if (s_ent_tmr) { lv_timer_delete(s_ent_tmr); s_ent_tmr = NULL; }
    camera_entropy_stop();
#endif
    // The subtitle is the claim, and it is a WEAKER claim than the one it
    // replaces. "an attacker must beat all three" is true of a bad RNG and
    // false of bad firmware: all three sources are produced by this device, so
    // firmware that lies produces all three lies together. What is honestly
    // true is that no ONE of them decides the wallet -- and the reader who
    // wants more than that is handed the dice path on the fourth line, because
    // dice is the only source here that can be checked off the device.
    wt_explain_t x = {
        .title  = tr(STR_W_ENT_MIX_T),
        .sub    = tr(STR_W_ENT_MIX_S),
        .icon   = LV_SYMBOL_SHUFFLE,
        .body   = tr(STR_W_ENT_MIX_B2),
        .ok_txt = tr(STR_C_OK),
        .mode   = WT_GRID_ICONS,
        .icons  = ENT_MIX_ICONS,
        .icons_count = sizeof ENT_MIX_ICONS / sizeof ENT_MIX_ICONS[0],
    };
    lv_obj_t *ovl = wt_explain_open(s_scr, &x);
    (void)ovl;                       // read only by the device branch below
    // The AUDIT pill that sat here moved to Settings with the audit itself:
    // the wizard is the wrong moment to hold a 0.5MB card write, and the
    // audit proves the mechanism, not this seed. The card's text still names
    // the doubt; Settings holds the answer.
#ifndef SIMULATOR
    // The card is an OVERLAY, not a replacement screen, so the entropy screen
    // is still underneath with a stopped camera and no poll timer. Rebuild it
    // when the overlay goes: there is no BACK button to hang this on, because
    // an explainer closes on a tap anywhere.
    if (ovl) lv_obj_add_event_cb(ovl, ent_mix_closed_cb, LV_EVENT_DELETE, NULL);
    else     entropy_screen();
#endif
}

// ---- ADDENDUM-01 section 2: the entropy screen's right column ----
// The old screen had a title, a subtitle and nothing else, because the camera
// wrote all 480x800 every frame with LVGL suppressed, so anything drawn here
// was covered before it could be read.
//
// What that cost: the second source was invisible. The subtitle claims two
// sources and says neither one decides, and a reader had no way to check that
// claim at the exact moment their keys were being made. Worse, a reader who
// believed only the camera mattered would think a dim room produces a weak
// wallet, which is false.
//
// So the second source gets a bar that is already FULL when you arrive. That is
// the whole argument, made visually: the chip has been contributing since boot
// and there is nothing to aim. camera_spike.c now confines the preview to the
// left column (camera_spike_set_preview_rect) and main.c lets LVGL paint
// outside it, so this column is on screen while the video runs.
// Vertical budget, measured rather than guessed. mk_screen2 draws its own two
// line subtitle from y=66, which runs to about 120, so content starts at 128.
// The floor is WT_CONTENT_BOTTOM (398). That leaves 270: a 200 tall preview with
// its readiness line under it on the left, and two 96 tall cards plus the
// equation on the right, both landing clear of the bar.
#if KISS_NARROW
// The 3.5in has 168 px between the two line subtitle and the band for what the
// wide board spreads over 270. Scaled, both source captions ran off their
// cards' right edge, each note lost its descenders to the card's bottom border,
// the bar sat on the caption's baseline and the equation card crossed the band.
// So: the preview takes the width the source column leaves it, its corner
// marks level with the sources' top at 86; the sources are two open blocks
// with no box to pad, caption, bar and a two line note; and the equation card
// closes the same column at 212..248.
//
// 156x99, where it was 150x100. Taller would push the readiness line under it
// further toward the band, and its longest translations already need five
// lines there; 156 puts the right marks 6 px short of the captions, and every
// pixel of it is a pixel more for that line to wrap in. 99 is exact at 3/16
// with the sensor turned a quarter, so the picture is 528x832 of the sensor
// (camera_spike.c, orient_geometry), where the fixed 2x crop showed 200x300.
#define ENT_CAM_X   SX(48)
#define ENT_CAM_Y   91
#define ENT_CAM_W   156
#define ENT_CAM_H   99
#define ENT_SRC_Y   86
#define ENT_SRC_GAP  5
#define ENT_CARD_H  58
#define ENT_COL_X   195
#define ENT_COL_W   (SX(752) - ENT_COL_X)
#define ENT_BAR_W   ENT_COL_W
#define ENT_EQ_H    36
#else
// 300x200 lands on 8/16 under the widest-crop rule, so the picture is 400x600
// of the 1288x728 frame -- exactly what the fixed 2x crop gave it before the
// rule existed, because 8/16 IS 2x. The scan screen was reshaped to reach a
// wider scale (kiss_scan.c, SCN_CAM_W) and this box is NOT, and the reason is
// the line under it rather than the arithmetic.
//
// The arithmetic first: the module sits a quarter turn to the screen, so the
// crop needs 16*W/N <= 728 rows and it is the WIDTH that pins N from below.
// 273 wide reaches 6/16 at 273x201 -- a 536x728 crop, the sensor's whole height
// instead of 82% of it. What that costs is 27 px off the readiness line beside
// the dot, whose longest translations already need several wrapped lines in the
// 62 px between this box and the content floor. And it buys nothing measurable:
// the entropy accumulator subsamples the RAW frame at a fixed stride
// (camera_spike.c, ENT_SUB_STRIDE) and never the preview crop, so what the crop
// leaves out is still being weighed. Here the preview only has to show that the
// camera is alive and pointed at something.
#define ENT_CAM_X   SX(48)                  // the preview column, landscape UI space
#define ENT_CAM_Y   SY(128)
#define ENT_CAM_W   SX(300)
#define ENT_CAM_H   SY(200)
#define ENT_SRC_Y   ENT_CAM_Y
#define ENT_SRC_GAP SY(8)
#define ENT_CARD_H  SY(96)
#define ENT_COL_X   SX(372)                 // the source cards
#define ENT_COL_W   SX(380)
#define ENT_BAR_W   (ENT_COL_W - SX(28))
#define ENT_EQ_H    SY(56)
#endif

static lv_obj_t *s_ent_bar1, *s_ent_bar2, *s_ent_state, *s_ent_dot;
static lv_obj_t *s_ent_capture;
// The equation's chips are STATE, not decoration, so they are held and driven.
static lv_obj_t *s_ent_c1, *s_ent_c2, *s_ent_c3, *s_ent_cr;

// One source card: caption, bit count right aligned, a bar, and a note. Returns
// the bar so the caller can drive it, and hands back the card itself through
// out_card for the one caller that has to strike the whole card through.
static lv_obj_t *ent_card(int y, int cap, int note, bool full, lv_obj_t **out_card)
{
    lv_obj_t *card = lv_obj_create(s_scr);
    lv_obj_remove_style_all(card);
    lv_obj_set_pos(card, ENT_COL_X, y);
    lv_obj_set_size(card, ENT_COL_W, ENT_CARD_H);
#if !KISS_NARROW
    lv_obj_set_style_radius(card, SX(10), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, WT_HAIR, 0);
    lv_obj_set_style_bg_color(card, WT_PANEL, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
#endif
    lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

#if KISS_NARROW
    // Open on the 3.5in, flush to the column: the box's 8 px of inset each side
    // is what pushed WHAT YOU POINT AT off the edge.
    const int pad_x = 0, cap_y = 0, bar_y = 19, note_y = 24, note_h = 34;
#else
    const int pad_x = SX(14), cap_y = SY(12), bar_y = SY(34), note_y = SY(44),
              note_h = SY(50);
#endif
    lv_obj_t *c = wt_lbl(card, tr(cap), pad_x, cap_y, wt_font14(), MUT_COL);
    lv_obj_set_style_text_letter_space(c, 1, 0);
#if KISS_NARROW
    // Held to the column. Flush, the caption still ran past the panel's edge
    // in Russian -- ИСТОЧНИК 1 and its three spaces before КУДА НАВОДИТЕ -- so
    // it gives its tracking first and then elides inside the column rather
    // than off the glass.
    {
        lv_point_t cs;
        lv_text_get_size(&cs, tr(cap), wt_font14(), 1, 0, LV_COORD_MAX,
                         LV_TEXT_FLAG_NONE);
        if (cs.x > ENT_COL_W) lv_obj_set_style_text_letter_space(c, 0, 0);
        lv_obj_set_width(c, ENT_COL_W);
        lv_obj_set_height(c, lv_font_get_line_height(wt_font14()));
        lv_label_set_long_mode(c, LV_LABEL_LONG_DOT);
    }
#endif
    // No bit count here, deliberately. Both source cards used to carry "128
    // bits" in this corner and the tap screen budgets its 64 taps at 128 too,
    // with the equation below joining them 1 + 2 + 3. Three 128s and two plus
    // signs read as 384 bits, and the answer is 128: mix3 is
    // SHA256(cam || trng || taps) and kiss_setup_entropy keeps 16 bytes of
    // it. Mixing buys independence, not width -- which is exactly what the
    // subtitle already claims ("no single one decides your wallet") and what
    // the numbers were quietly contradicting.
    //
    // The figure itself is not lost: it is on the word count screen, where it
    // describes the mnemonic's capacity and is true.

    // Track, then the fill on top of it. Two plain objects rather than a slider:
    // nothing here is draggable and a slider brings knob styling to suppress.
    lv_obj_t *track = lv_obj_create(card);
    lv_obj_remove_style_all(track);
    // 34, not 42. Eight pixels off the gap above the bar is what lets the note
    // below it hold TWO lines of font23 inside a 96px card -- it was font14,
    // and font14 is for marks. The caption ends at 30, so the bar still clears
    // it by four.
    lv_obj_set_pos(track, pad_x, bar_y);
    lv_obj_set_size(track, ENT_BAR_W, SY(5));
    lv_obj_set_style_radius(track, SX(100), 0);
    lv_obj_set_style_bg_color(track, WT_DIV, 0);
    lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
    lv_obj_remove_flag(track, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(track, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *fill = lv_obj_create(track);
    lv_obj_remove_style_all(fill);
    lv_obj_set_pos(fill, 0, 0);
    lv_obj_set_size(fill, full ? ENT_BAR_W : 0, SY(5));
    lv_obj_set_style_radius(fill, SX(100), 0);
    lv_obj_set_style_bg_color(fill, OK_COL, 0);
    lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, 0);
    lv_obj_remove_flag(fill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(fill, LV_OBJ_FLAG_SCROLLABLE);

    // 44: the bar ends at 39 and two font23 lines are 50, so the second line
    // lands on 94 inside a 96 tall card. It was 52 with a font14 note, which
    // fitted and could not be read -- and the right column of this screen is
    // three boxes packed to WT_CONTENT_BOTTOM, so the eight pixels had to come
    // from inside the card rather than from the page.
    lv_obj_t *n = wt_lbl(card, tr(note), pad_x, note_y, wt_font23(), MUT_COL);
    lv_obj_set_width(n, ENT_BAR_W);
    // HEIGHT PINNED to the two lines the card has room for, so a third line is
    // CLIPPED rather than drawn over the card below -- and clipped is what the
    // overlap gate can see. Unpinned it grew silently past the card's edge.
    lv_obj_set_height(n, note_h);
    lv_label_set_long_mode(n, LV_LABEL_LONG_WRAP);
    if (out_card) *out_card = card;
    return fill;
}

// Light one of the equation's chips, or leave it as an unmet promise. A chip is
// two objects -- the box and the label inside it -- so both move or the change
// reads as a rendering fault.
static void ent_chip_lit(lv_obj_t *c, bool lit)
{
    if (!c) return;
    lv_color_t col = lit ? OK_COL : WT_DIM;
    lv_obj_set_style_border_color(c, col, 0);
    lv_obj_t *l = lv_obj_get_child(c, 0);
    if (l) lv_obj_set_style_text_color(l, col, 0);
}

// ---- the source receipt, between the last tap and the seed words ----
// The entropy screen says four sources go in and the "?" names them, but once
// the seed existed nothing said they had. This is that: one row per source,
// wearing the explainer's mark for it, and a four character tag of what that
// source gave this time (kiss_entropy_tag). The tags are new on every run, so
// a source that stopped moving shows the same tag twice. They tell nothing
// about the seed.
//
// The names are short keys of their own, not the explainer's terms. WHAT YOU
// POINT AT is seventeen letters, and a caption lane that holds it at the
// smallest rung has no room left for the third longer a translation runs.
//
// A dead lens keeps its row and says it was not used, rather than dropping
// out: three rows under a "?" that promised four reads as a row that failed.
static const int RCPT_CAPS[4] = {
    STR_W_ENT_RCPT_CAM, STR_W_ENT_RCPT_CHIP, STR_W_ENT_RCPT_TAPS,
    STR_W_ENT_RCPT_TIME,
};

static void rcpt_next_cb(lv_event_t *e) { (void)e; words_screen(); }

static void rcpt_screen(const uint8_t tags[8], bool lens)
{
    mk_screen2(tr(STR_W_ENT_RCPT_T), tr(STR_W_ENT_RCPT_S));

    // The framed subject is the refusal screen's equation with the other
    // ending: the sources, each in the mark its row below wears, lit, and the
    // words they made. A dead lens is the one chip left unlit.
    lv_obj_t *card = wt_card(s_scr, SX(48), SY(132), SX(704), SY(56));
    lv_obj_t *col = lv_obj_create(card);
    lv_obj_remove_style_all(col);
    lv_obj_set_pos(col, 0, 0);
    lv_obj_set_size(col, SX(704), SY(56));
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *row = wt_diagram_row(col);
    for (int i = 0; i < 4; i++) {
        if (i) wt_diagram_op(row, "+");
        ent_chip_lit(wt_chip(row, ENT_MIX_ICONS[i], false), i || lens);
    }
    wt_diagram_op(row, LV_SYMBOL_RIGHT);
    ent_chip_lit(wt_chip(row, tr(STR_W_ENT_RESULT), false), true);

    char val[4][8];
    wt_fact_t f[4];
    for (int i = 0; i < 4; i++) {
        snprintf(val[i], sizeof val[i], "%02x%02x", tags[2 * i], tags[2 * i + 1]);
        f[i] = (wt_fact_t){ .cap = tr(RCPT_CAPS[i]), .val = val[i],
                            .icon = ENT_MIX_ICONS[i] };
    }
    if (!lens) {
        f[0].val = tr(STR_W_ENT_RCPT_OFF);
        f[0].icon_col = WT_DIM;
    }
#if !KISS_NARROW
    // One caption size for the block, which the 3.5in already gets from the
    // kit. Here each caption steps down on its own, so one long translation
    // would sit a size under the three rows beside it.
    bool small = false;
    for (int i = 0; i < 4; i++) {
        lv_point_t cs;
        lv_text_get_size(&cs, f[i].cap, wt_chrome28(f[i].cap), 2, 0,
                         LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (cs.x > WT_FACT_CAP_W - 4) small = true;
    }
    for (int i = 0; small && i < 4; i++) f[i].cap_font = wt_chrome23(f[i].cap);
#endif
    // Hung from the band like every explainer's rows, never into the card.
    const int floor_y = SY(132) + SY(56) + SY(14);
    int y = WT_CONTENT_BOTTOM - WT_FACT_BAND_GAP - wt_facts_height(f, 4);
    if (y < floor_y) y = floor_y;
    wt_facts(s_scr, y, f, 4);
    kiss_wipe(val, sizeof val);

    // The way on only, in the slot the words screen's own way on takes, so
    // nothing moves under the thumb when the words appear. No CANCEL: on a
    // signer with no keys it closes setup onto the game, which is why the
    // chooser dropped its own (see choose_screen), and the words screen one
    // tap on still has the exit its own rule asked for.
    wt_arrow_action(s_scr, tr(STR_W_CKSUM_GO), false, true, SX(430), WT_ACTION_Y,
                    SX(322), true, rcpt_next_cb, NULL);
}

// What this function has already PAINTED. -1 is "nothing yet", so the first
// call after a screen build always draws every part.
//
// These exist because of the camera, not to save cycles. With a preview rect
// set, camera_spike stops flipping framebuffers and writes the video into the
// SAME buffer LVGL paints this column into (camera_spike.c, show_frame), and
// rot_flush in main.c accepts that an LVGL repaint lands on top of the video for
// one frame -- explicitly "only while something is actually being repainted".
//
// This sync runs on an 80ms poll, and LVGL has no early-out to lean on:
// lv_obj_set_local_style_prop ends in lv_obj_refresh_style on EVERY call, same
// value or not. So an unguarded sync invalidates a dozen objects 12.5 times a
// second for as long as the camera is live, "something is being repainted"
// becomes permanently true, and the owner watches a black box crawl over their
// own video. Comparing first is what keeps the steady state silent.
static int s_ent_last_pct   = -1;
static int s_ent_last_key   = -1;
static int s_ent_last_ready = -1;    // tri-state, so the first paint is forced

// Drive source one's bar, the state line and the equation from the camera's
// meter. Runs on the same LVGL timer that polls for the capture result.
static void ent_ui_sync(int pct, int reason)
{
    if (s_ent_bar1 && pct != s_ent_last_pct) {
        lv_obj_set_width(s_ent_bar1, ENT_BAR_W * pct / 100);
        s_ent_last_pct = pct;
    }
    bool ready = pct >= 100;

    // Four states, and each one is an INSTRUCTION. It used to be two lines, and
    // the not-ready one ("point at something with more detail") was a guess
    // dressed as advice: the screen had no idea whether the view was too dark
    // or simply not arriving, so it said the same thing either way. Now that a
    // frame can score zero for two different reasons, a holder watching a bar
    // that will never move on its own has to be told which one they are in.
    //
    // Keyed on the STRING rather than on `reason`, because two reasons can pick
    // the same line and re-setting a label to the text it already holds is a
    // full invalidation for no visible change.
    int k = ready       ? STR_W_ENT_DONE1
          : reason == ENT_R_DARK  ? STR_W_ENT_LOW
          : reason == ENT_R_STILL ? STR_W_ENT_STILL
          : STR_W_ENT_GOING;
    if (s_ent_state && k != s_ent_last_key) {
        lv_label_set_text(s_ent_state, tr(k));
        lv_obj_set_style_text_color(s_ent_state,
                                    ready ? OK_COL
                                    : k == STR_W_ENT_GOING ? MUT_COL : WARN_COL, 0);
        s_ent_last_key = k;
    }

    // Everything below moves on the SAME edge -- the moment source one fills --
    // so it is one comparison and not five. Chips 2, 3 and the result never
    // change at all after the first paint; they were being rewritten twelve
    // times a second to say exactly what they already said.
    //
    // The equation reads as state, not as a picture. Chip 2 is lit from the
    // moment the screen opens because the chip's own noise has been running
    // since boot and its bar is already full; chip 1 lights when the camera
    // fills; chip 3 stays dark because it is collected on the NEXT screen, and
    // so does the result, which is what the three of them ADD UP TO rather than
    // something already in hand. Drawing "12 WORDS" in the accent while a
    // source was still missing was the screen claiming to be finished.
    if ((int)ready != s_ent_last_ready) {
        if (s_ent_dot)
            lv_obj_set_style_bg_color(s_ent_dot, ready ? OK_COL : WT_EDGE, 0);
        ent_chip_lit(s_ent_c1, ready);
        ent_chip_lit(s_ent_c2, true);
        ent_chip_lit(s_ent_c3, false);
        ent_chip_lit(s_ent_cr, false);

        // The CAPTURE action is the discoverable form of "tap anywhere", which
        // still works. Disabled until source one is full, because a capture
        // below the gate is refused by camera_spike anyway and a button that
        // silently does nothing reads as a missed touch.
        if (s_ent_capture) {
            lv_obj_set_style_opa(s_ent_capture, ready ? LV_OPA_COVER : LV_OPA_40, 0);
            if (ready) lv_obj_add_flag(s_ent_capture, LV_OBJ_FLAG_CLICKABLE);
            else       lv_obj_remove_flag(s_ent_capture, LV_OBJ_FLAG_CLICKABLE);
        }
        s_ent_last_ready = ready;
    }
}

// The camera and dice paths both end at kiss_setup_entropy(); the cards path
// ends at the same words_screen from its own picker. This screen is the only
// fork between the three. Camera is convenient and multi-source; dice is
// single-source but recomputable off-device; cards is the owner's own words
// with no machine randomness at all.
//
// Camera restores the creation default (12 words) because a BACK out of a
// count screen can arrive here carrying s_count = 24. Its three source story
// and its result chip are both built around one length, and nothing in that
// path can be recomputed off the device anyway, so the extra 128 bits would be
// margin the owner has to take on trust.
//
// Dice asks. It is the one creation path whose entropy the owner supplies and
// can recompute on any computer, which makes it the path where somebody wants
// 256 bits badly enough to roll for them -- and the floor for that was written,
// reasoned and tested from the start (DICE_FLOOR_256 = 99, 99 x log2 6 ~ 256)
// while no screen could reach it. 12 is still what most owners should pick and
// still what the count screen lists first; the choice is no longer made for
// them by a callback.
#if KISS_NARROW
// Three chooser rows under a subtitle, on the 3.5in. The kit's grid scales to
// 62 tall on a 66 pitch from 64, which cuts the third row's bottom edge 4 px
// under the band. 58 on a 63 pitch ends it at 248, six clear, and a row still
// holds its label and its sentence with room above and below both.
#define SETUP_CHOICE_H     58
#define SETUP_CHOICE_Y(i)  (WT_CHOICE_Y(0) + (i) * 63)
#else
#define SETUP_CHOICE_H     WT_CHOICE_H
#define SETUP_CHOICE_Y(i)  WT_CHOICE_Y(i)
#endif

static void method_cam_cb(lv_event_t *e)  { (void)e; s_cards = false; s_dice = false; s_count = 12; entropy_screen(); }
// Dice goes STRAIGHT to the keypad now, at 12, the same as the camera beside
// it. It went through the count screen so the 99 roll floor was reachable, and
// that floor is what this gives up.
//
// The owner's call, and the argument is the one already written a few hundred
// lines down: 128 bits is not brute forceable by anything, so the extra 128
// buys margin against nothing. What it did buy was a screen asking a newcomer
// to choose between two numbers neither of which they can evaluate, on the way
// to making the only key they will ever have. Restore still offers both, where
// the count is not a choice but a fact about the paper in the owner's hand.
static void method_dice_cb(lv_event_t *e) { (void)e; s_cards = false; s_dice = true;  s_base = 6; s_count = 12; dice_screen(); }
// Cards goes to 12 as well, so all three creation paths now make the same
// thing. It had the best case for keeping the choice -- the count decides how
// many cards the OWNER physically draws, which is their cost and not the
// device's -- and it still loses, because a newcomer meeting the question at
// all has to answer it, and the honest answer is that it does not matter.
// 23 hand drawn cards instead of 11 buys margin against nothing.
static void method_cards_cb(lv_event_t *e) { (void)e; s_cards = true; s_dice = false; s_count = 12; cards_intro_screen(); }

static void method_screen(void)
{
    // NOT STR_W_HOWMANY: this screen forks camera against dice, and it wore the
    // word-count screen's subtitle asking how many words. Nothing on it answers
    // that question.
    mk_screen(tr(STR_W_NEW_T), tr(STR_W_METHOD_S));
    // Its OWN name, not the screen title again. This row wore STR_W_CHOOSE_NEW
    // and STR_W_NEW_NOTE, which are right one screen up where the choice is new
    // words against RESTORE -- here they made the default method the only one
    // that never said what it does, under a title saying the same words back.
    // "made on this signer" then read as the hardware inventing a seed on its
    // own, which is both frightening and untrue: an owner aims the camera and
    // taps, and the chip's noise is the third input, not the only one.
    // ONE size for the three sublines. Sized per row, the shortest sentence on
    // the page renders a rung larger than the others and the list reads ragged.
    const char *const MSUB[3] = { tr(STR_W_MIX_NOTE), tr(STR_W_METHOD_DICE_S),
                                  tr(STR_W_CARDS_NOTE) };
    const lv_font_t *msf = wt_row_sub_font(MSUB, 3, WT_CHOICE_W, SETUP_CHOICE_H,
                                           true, true);
    wt_row_x(s_scr, LV_SYMBOL_IMAGE, tr(STR_W_CHOOSE_MIX), tr(STR_W_MIX_NOTE), msf,
             NULL, NULL, WT_INK, false, WT_CHOICE_X, SETUP_CHOICE_Y(0),
             WT_CHOICE_W, SETUP_CHOICE_H, method_cam_cb, NULL);
    // Its OWN title and subline, not W_CHOOSE_DICE and W_DICE_NOTE: both of
    // those are also what settings prints under MADE WITH for a seed that was
    // rolled, where naming the coin would describe a path this seed did not
    // take. Here the row leads to both, and it has to SAY so in the title --
    // somebody who owns a coin and no die reads three titles down this page,
    // and a row called DICE is a row they never open.
    //
    // The two costs belong on the subline for the same reason: 128 flips is
    // 2.6x the taps of 50 rolls, and nobody should meet that number for the
    // first time on tap 60.
    wt_row_x(s_scr, LV_SYMBOL_LIST, tr(STR_W_METHOD_DICE_T), tr(STR_W_METHOD_DICE_S),
             msf, NULL, NULL, WT_INK, false, WT_CHOICE_X, SETUP_CHOICE_Y(1),
             WT_CHOICE_W, SETUP_CHOICE_H, method_dice_cb, NULL);
    // KEYBOARD, not SHUFFLE. This row's whole subject is a word LIST the owner
    // cuts up and picks from, and a shuffle mark is the last thing on this
    // screen that reads as a deck of playing cards -- which is exactly how the
    // mode kept being misread. The glyph now says what the owner does here.
    wt_row_x(s_scr, LV_SYMBOL_KEYBOARD, tr(STR_W_CHOOSE_CARDS), tr(STR_W_CARDS_NOTE),
             msf, NULL, NULL, WT_INK, false, WT_CHOICE_X, SETUP_CHOICE_Y(2),
             WT_CHOICE_W, SETUP_CHOICE_H, method_cards_cb, NULL);
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_BACK_X,
                    WT_ACTION_Y, SX(140), true, goto_choose_cb, NULL);
}

// ---- dice screen ----
// The card sits on the y=96 content line and runs to 394, four clear of
// WT_CONTENT_BOTTOM: the histogram needs the height, and the only direction
// with any was up.
// The card is on the 704 page lane now (48..752), not the 600 it was drawn at.
// Nothing else on the device is 600 wide, and the 100px gutters it left were
// paid for by every element inside it: the keys, the columns, the bit strip and
// the one sentence explaining the hash all ran narrow so a margin could be
// wide. 704 is +104px of key and +104px of reading width for no layout risk,
// since the lane is the one every other screen already builds against.
#define DICE_CARD_X    SX(48)
#define DICE_CARD_W   SX(704)
#if KISS_NARROW
// 66 and at most 183 on the 3.5in: scaled, the card ran from 64 to 262, four
// pixels under the subtitle and with its hash line through the band. Its height
// is set once the note has been measured (see dice_screen_build).
#define DICE_CARD_Y     66
#define DICE_CARD_H    183
#else
#define DICE_CARD_Y    SY(96)
#define DICE_CARD_H   SY(298)
#endif
#define DICE_LANE     (DICE_CARD_W - 36)   // 18px inset each side: 668
#if KISS_NARROW
// The 3.5in's keys run to 8 px of the card's inside edges with 5 px between
// them: 63 px faces from 61, 198 px coin sides from 194. Scaled, the wide
// board's 18 px inset and 10 px gaps came to 11 and 6, which a thumb pays for
// in key and gets back as nothing.
#define DICE_KEY_X      8
#define DICE_KEY_W     63   // (420 - 2*8 - 5*5) / 6, in the card's 420 inside
#define DICE_KEY_H     42
#define DICE_KEY_GAP    5
#define DICE_KEY_W2   198   // (420 - 2*8 - 8) / 2
#define DICE_KEY_GAP2   8
#else
#define DICE_KEY_X    SX(18)
#define DICE_KEY_W    SX(103)   // (668 - 5*10) / 6
#define DICE_KEY_H     SY(60)
#define DICE_KEY_GAP   SX(10)
// Base 2 spends the four key slots a coin does not need on the two it does:
// 18..342 and 362..686, the same lane the six keys fill. 128 taps is a long
// session and a 324px key is the difference between it being one.
#define DICE_KEY_W2   SX(324)   // (668 - 20) / 2
#define DICE_KEY_GAP2  SX(20)
#endif
// The rows, top to bottom, with what each one costs. Every gap here was spent
// buying the note below a readable size: it was a font14 sentence in a 44px
// band, which is the bug this file's house rules name four times over.
#if KISS_NARROW
// The same rows in the 3.5in card, each packed to the face it holds rather
// than scaled from the wide canvas's: keys 8..50, tracks 54..76, counts 77..94,
// tally 96..118, and the note from 124 with a box that holds two lines, so a
// longer locale wraps instead of landing on the hash. The keys took their 4 px
// from the tracks, which still stand twice the fair share at 22.
#define DICE_KEY_Y       8
#define DICE_BAR_TOP    54
#define DICE_BAR_H      22
#else
#define DICE_KEY_Y     SY(16)   // keys   16..76
#define DICE_BAR_TOP   SY(84)   // tracks 84..128
#define DICE_BAR_H     SY(44)   // full height = TWICE the fair share, so the fair
                            //   share tick always sits at exactly half height
#endif
// A column is HALF the key it belongs to, rather than a fixed 40. Under a
// coin's 324px key a 40px stub read as a column that had failed to draw, and
// the histogram is the evidence this screen exists to show.
#define DICE_BAR_W    (DICE_KEY_W / 2)
#define DICE_BAR_BASE (DICE_BAR_TOP + DICE_BAR_H)
#define DICE_TICK_Y   (DICE_BAR_TOP + DICE_BAR_H / 2)
#if KISS_NARROW
#define DICE_CNT_Y      77
#define DICE_TALLY_Y    96
#define DICE_NOTE_Y    124
#define DICE_NOTE_H     36
#else
#define DICE_CNT_Y    SY(132)   // counts 132..163 at font23. A count under a column
                            // is the evidence the histogram exists to show, so
                            // it is read, so it is not font14.
#define DICE_TALLY_Y  SY(166)   // tally  166..204 at mono28
#define DICE_NOTE_Y   SY(206)   // note   206..244: 38 tall, which is both enough
#define DICE_NOTE_H    SY(38)   //   for font23 and enough that the FIT gate polices
                            //   it (a body under 36 tall is the box deciding).
#endif
#define DICE_BITS_Y   248   // strip  248..260
#define DICE_FP_Y     SY(264)   // hash   264..295 at mono23, 3 clear of the card
#define DICE_BITS_N    64
#define DICE_BITS_P    10   // 9px cell, 1px gap: 64 of them span 639 of 668

static lv_obj_t *s_dice_card;
static lv_obj_t *s_dice_tally;
static lv_obj_t *s_dice_done;
static lv_obj_t *s_dice_fp;        // live SHA256 fingerprint, for the owner to check
static lv_obj_t *s_dice_eye;       // the mark that says the line above can be tapped
static bool     s_dice_fp_full;    // tap it to reveal every byte that becomes the seed
static lv_obj_t *s_dice_bits[DICE_BITS_N];  // the hex above, as bits
static lv_obj_t *s_dice_fill[6];   // histogram fills, grown up from the base
static lv_obj_t *s_dice_cnt[6];    // exact count under each column
static lv_obj_t *s_dice_chip;      // the one status coloured element on the screen
static int      s_dice_last_verdict;
static lv_obj_t *s_dice_mode[2];   // DICE / COIN, on the title's row
static int      s_dice_last_live;  // whether they were last drawn live

// How many keys, and how wide. The module owns the base for the run, so the
// screen asks it rather than keeping a second copy that can disagree.
static int dice_faces(void) { return kiss_dice_base() == 2 ? 2 : 6; }
static int dice_key_w(void) { return dice_faces() == 2 ? DICE_KEY_W2 : DICE_KEY_W; }
static int dice_pitch(void)
{
    return dice_key_w() + (dice_faces() == 2 ? DICE_KEY_GAP2 : DICE_KEY_GAP);
}
static int dice_bar_w(void) { return dice_key_w() / 2; }
static int s_dice_bar_w = DICE_BAR_W;   // what the live columns were built at

// See the forward declaration above mk_screen. Arrays as well as scalars: the
// bit strips are read by their own screens' refreshes through s_tap_bits[0] /
// s_dice_bits[0] as a "was it built" test, which a stale pointer answers yes
// to just as convincingly as a live one.
static void widgets_drop(void)
{
    card_stop();
    memset(s_tap_bits, 0, sizeof s_tap_bits);
    s_tap_count = NULL; s_tap_card = NULL;

    s_ent_bar1 = s_ent_bar2 = s_ent_state = s_ent_dot = s_ent_capture = NULL;
    s_ent_c1 = s_ent_c2 = s_ent_c3 = s_ent_cr = NULL;

    memset(s_dice_bits, 0, sizeof s_dice_bits);
    memset(s_dice_fill, 0, sizeof s_dice_fill);
    memset(s_dice_cnt, 0, sizeof s_dice_cnt);
    s_dice_card = NULL; s_dice_tally = NULL; s_dice_done = NULL;
    s_dice_fp = NULL; s_dice_eye = NULL; s_dice_chip = NULL;
    s_dice_mode[0] = s_dice_mode[1] = NULL;
}

// The floor is not derived here any more: kiss_dice_judge computes it from
// the byte need, so the screen reads it off the verdict struct and cannot
// disagree with the module about where DONE unlocks.
static unsigned dice_need(void) { return s_count == 24 ? 32 : 16; }

// The "?" beside the verdict chip. Same canonical explainer as every other "?"
// on the device; unlike the entropy screen's there is no camera to stop and
// restart, so it is a plain overlay with no teardown. First glyph is the LIST
// mark method_screen already puts on the DICE row, so the marks agree.
// A fourth row, and it is the one a newcomer actually needed: the card used to
// explain the CHECKER and never the point. Dice exist on a signer so the owner
// does not have to take this device's word for its own randomness, and nothing
// on the screen said so -- the SHA256 sat under the tally with no reason
// attached. That line cannot live on the note itself: DICE_NOTE_Y 210 to
// DICE_FP_Y 250 is 40px, two font14 lines, and a longer locale would land on
// the fingerprint. The card has the room, so the reason goes here.
// Three claims, three marks, and the count went 4 -> 2 -> 3 for a reason each
// time. Four was a glossary -- COUNTS, ORDER, REFUSED, YOURS TO CHECK -- which
// is a reference card for somebody who already knows. Two was what a reader
// needs AFTER a refusal: what gets refused, and whether they lost anything.
//
// The third is what a reader needs BEFORE one, and it was the only question the
// card never answered: why am I doing this by hand at all. It goes first
// because a newcomer taps "?" on tap three, not on tap fifty, and the honest
// answer -- the randomness is yours, so you do not have to take the device's
// word for its own -- is the whole reason this path exists. The title says so
// now too; it used to name the checker, which is rows two and three.
//
// That line is not gone, it is where it belongs: the dice screen already prints
// "SHA256 of your rolls. recompute it offline to check." under the strip, for
// the reader who wants it.
static const char *const DICE_HELP_ICONS[] = {
    WT_ICON_KEY,
    LV_SYMBOL_WARNING,
    LV_SYMBOL_OK,
};

// The arrow the dice screen never drew. YOURS TO CHECK tells the owner to
// recompute the SHA256 offline, and stops there -- so a reader who does it is
// left holding a number with nothing said about what it is FOR. It is the
// words: feed that hash to any BIP39 tool and the same list comes back. Two
// chips say so in the space a sentence would need, and unlike a sentence they
// are the same two marks the reader already met on the screen behind the card.
//
// Deliberately costs no translation. SHA256 is a literal everywhere, and the
// word count reuses the strings the count screen already ships in 21 locales,
// so this row can never be the thing that fails a fit check.
static int aside_dice_flow(lv_obj_t *p, int x, int y, int w)
{
    lv_obj_t *col = aside_col(p, x, y, w);

    // YOUR ROLLS, not SHA256. The acronym was the left hand chip, with nothing
    // on the screen behind the card to say what it was -- so the diagram opened
    // on a term the reader had never met and ended on one they had, which is
    // the wrong way round. It also skipped the only part they DID: their own
    // rolls, entered by hand, one at a time.
    //
    // SHA256 has not been hidden. It sits on the dice screen itself, under the
    // bit strip ("SHA256 of your rolls. recompute it offline to check."), where
    // the reader who wants it already is -- a term with a definition beside it
    // rather than
    // a chip standing on its own.
    char buf[WT_ICON_TEXT_MAX];
    lv_obj_t *row = wt_diagram_row(col);
    snprintf(buf, sizeof buf, "%s %s", LV_SYMBOL_REFRESH, tr(STR_D_ROLLS));
    wt_chip(row, buf, false);
    wt_diagram_op(row, LV_SYMBOL_RIGHT);
    // s_count is pinned to 12 on the way in (method_dice_cb), but dice_need
    // already refuses to assume that, and a chip that disagrees with the words
    // the owner is about to be shown is worse than the branch costs.
    snprintf(buf, sizeof buf, "%s %s", LV_SYMBOL_LIST,
             tr(s_count == 24 ? STR_W_24 : STR_W_12));
    wt_chip(row, buf, true);

    lv_obj_update_layout(col);
    return lv_obj_get_height(col);
}

static void dice_help_cb(lv_event_t *e)
{
    (void)e;
    wt_explain_t x = {
        .title  = tr(STR_W_DICE_HELP_T),
        .icon   = LV_SYMBOL_LIST,
        .body   = tr(STR_W_DICE_HELP_B2),
        .ok_txt = tr(STR_C_OK),
        .mode   = WT_GRID_ICONS,
        .icons  = DICE_HELP_ICONS,
        .icons_count = sizeof DICE_HELP_ICONS / sizeof DICE_HELP_ICONS[0],
        .aside  = aside_dice_flow,
    };
    wt_explain_open(s_scr, &x);
}

// The live histogram: six columns welded positionally to the six keys that
// feed them, with a hairline at the level a fair die homes in on. Krux ships
// the same information as a bar graph behind a "stats for nerds" menu plus a
// bit count; here the distribution IS the screen, and no bit count appears
// anywhere in the product, because the plug-in estimate reads ~3.6 bits under
// the promised 128 at 50 rolls and a number below the promise invites exactly
// the panic it was meant to prevent. The bits stay in kiss_dice_q.c and its
// tests, where they gate instead of alarm.
//
// On the tap screen's rule that a continuous bar would claim a measurement of
// quality: each column here is a COUNT, printed in figures directly under it.
// It claims nothing the number does not already state.
static void dice_bars_make(lv_obj_t *par, int faces, int bw, int x0, int pitch,
                           int y)
{
    s_dice_bar_w = bw;
    for (int i = 0; i < faces; i++) {
        lv_obj_t *tr = lv_obj_create(par);
        lv_obj_remove_style_all(tr);
        lv_obj_set_pos(tr, x0 + i * pitch, y);
        lv_obj_set_size(tr, bw, DICE_BAR_H);
        lv_obj_set_style_bg_color(tr, WT_DIV, 0);
        lv_obj_set_style_bg_opa(tr, LV_OPA_COVER, 0);
        lv_obj_remove_flag(tr, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(tr, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *f = lv_obj_create(tr);
        lv_obj_remove_style_all(f);
        lv_obj_set_pos(f, 0, DICE_BAR_H);
        lv_obj_set_size(f, bw, 0);
        lv_obj_set_style_bg_color(f, wt_accent(), 0);
        lv_obj_set_style_bg_opa(f, LV_OPA_COVER, 0);
        s_dice_fill[i] = f;
    }
    // The fair share line, drawn LAST so it crosses over the fills: a level
    // skyline against it says "a die did this" with no words in any locale.
    lv_obj_t *tick = lv_obj_create(par);
    lv_obj_remove_style_all(tick);
    lv_obj_set_pos(tick, x0 - DICE_KEY_GAP - SX(12), y + DICE_BAR_H / 2);
    lv_obj_set_size(tick, (faces - 1) * pitch + bw + 2 * (DICE_KEY_GAP + SX(12)), 1);
    lv_obj_set_style_bg_color(tick, WT_DIV, 0);
    lv_obj_set_style_bg_opa(tick, LV_OPA_COVER, 0);
}

static void dice_bars_set(const kiss_dice_q_t *q)
{
    // Full height is twice the fair share: count = n/base lands on the tick at
    // half, twice that tops out. Nothing references the floor, so the scale is
    // honest at roll 7 and at roll 320 alike. The base has to be in it or a
    // coin's two columns, whose fair share is n/2, would start clipped: at
    // base 6 this is the face*3*BAR_H/n it has always been.
    for (unsigned i = 0; i < q->base; i++) {
        if (!s_dice_fill[i]) continue;
        int h = 0;
        if (q->n) {
            h = (int)(q->face[i] * q->base * DICE_BAR_H / (2 * q->n));
            if (h > DICE_BAR_H) h = DICE_BAR_H;
        }
        lv_obj_set_pos(s_dice_fill[i], 0, DICE_BAR_H - h);
        lv_obj_set_size(s_dice_fill[i], s_dice_bar_w, h);
        if (s_dice_cnt[i]) {
            char b[8];
            snprintf(b, sizeof b, "%u", q->face[i]);
            lv_label_set_text(s_dice_cnt[i], b);
        }
    }
}

static void dice_refresh(void)
{
    unsigned n = kiss_dice_count();
    kiss_dice_q_t q;
    kiss_dice_judge(kiss_dice_digits(), n, kiss_dice_base(), dice_need(), &q);
    dice_bars_set(&q);

    if (s_dice_tally) {
        // Literal, not a translatable format. Past the floor the denominator
        // goes: there is no target left, and "60 / 50" reads as a fault.
        char buf[16];
        if (n <= q.floor) snprintf(buf, sizeof buf, "%u / %u", n, q.floor);
        else              snprintf(buf, sizeof buf, "%u", n);
        lv_label_set_text(s_dice_tally, buf);
    }
    if (s_dice_fp) {
        // First 8 bytes by default, enough to spot a mismatch. On tap, the
        // bytes that ACTUALLY become the seed -- 16 of them for twelve words,
        // not all 32. That is what an owner recomputing this offline has to
        // compare against, and showing the other half invited them to compare
        // a number the words were never made from.
        char fp[80] = "";
        uint8_t e[32];
        if (n > 0 && kiss_dice_peek(e) == 0) {
            unsigned bytes = s_dice_fp_full ? dice_need() : 8;
            for (unsigned i = 0; i < bytes; i++) snprintf(fp + i * 2, 3, "%02x", e[i]);
        }
        lv_label_set_text(s_dice_fp, fp);
        // Same eight bytes, drawn. The hex line is for a doubter with a laptop
        // and says nothing to anybody else; the strip says "this is the number
        // your rolls made" without a word, in the notation the words screen
        // uses again later. Live, because the lesson is in the CHANGE: one more
        // roll moves every cell, which is what a hash does and what no amount
        // of prose gets across.
        for (int b = 0; b < DICE_BITS_N; b++) {
            if (!s_dice_bits[b]) continue;
            bool on = n > 0 && ((e[b >> 3] >> (7 - (b & 7))) & 1);
            lv_obj_set_style_bg_color(s_dice_bits[b], on ? wt_accent() : WT_DIV, 0);
        }
        kiss_wipe(e, sizeof e);
    }
    // The source chooser is live only while the buffer is empty. The two bases
    // cannot be mixed, so a swap has to discard -- and a control that throws
    // away forty flips on a stray tap is exactly what the corner rule exists to
    // refuse. Greyed rather than hidden, the same argument DONE makes below:
    // UNDO back to nothing brings them back, and BACK is the way out regardless.
    if (s_dice_mode[0] && (int)(n == 0) != s_dice_last_live) {
        s_dice_last_live = (n == 0);
        for (int i = 0; i < 2; i++) {
            lv_obj_set_style_opa(s_dice_mode[i], n ? LV_OPA_40 : LV_OPA_COVER, 0);
            if (n) lv_obj_remove_flag(s_dice_mode[i], LV_OBJ_FLAG_CLICKABLE);
            else   lv_obj_add_flag(s_dice_mode[i], LV_OBJ_FLAG_CLICKABLE);
        }
    }
    if (s_dice_done) {
        // Disabled, not hidden: a control that pops into existence at roll 50
        // reads as a rendering fault, where a greyed one says "not yet".
        bool ready = n >= q.floor;
        lv_obj_set_style_opa(s_dice_done, ready ? LV_OPA_COVER : LV_OPA_40, 0);
        if (ready) lv_obj_add_flag(s_dice_done, LV_OBJ_FLAG_CLICKABLE);
        else       lv_obj_remove_flag(s_dice_done, LV_OBJ_FLAG_CLICKABLE);
    }
    if (s_dice_chip && q.verdict != s_dice_last_verdict) {
        // Guarded because wt_state_chip_set re-measures; the bars are not,
        // because the 132/n scale genuinely moves them on every press. Hidden
        // below the floor rather than disabled: a verdict that does not exist
        // yet is not a control, and "23 / 50" already says keep rolling.
        s_dice_last_verdict = q.verdict;
        if (q.verdict == WD_Q_SHORT) {
            lv_obj_add_flag(s_dice_chip, LV_OBJ_FLAG_HIDDEN);
        } else {
            char b[64];
            if (q.verdict == WD_Q_OK)
                snprintf(b, sizeof b, "%s", LV_SYMBOL_OK);
            else
                snprintf(b, sizeof b, "%s %s", LV_SYMBOL_WARNING,
                         tr(q.verdict == WD_Q_UNEVEN ? STR_W_DICE_UNEVEN
                                                     : STR_W_DICE_PATTERN));
            wt_state_chip_set(s_dice_chip, b,
                              q.verdict == WD_Q_OK ? OK_COL : WARN_COL);
            // A fixed inset, not one derived from the card width: this was
            // -(DICE_CARD_W - 540), which read as 60 only while the card was
            // 600 wide and silently became 164 when it grew.
            // On the tally's own top on the 3.5in: two pixels lower put the
            // chip's tint within 2 px of the note's first line under it.
            lv_obj_align(s_dice_chip, LV_ALIGN_TOP_RIGHT, -SX(60),
                         KISS_NARROW ? DICE_TALLY_Y : DICE_TALLY_Y + 2);
            lv_obj_remove_flag(s_dice_chip, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void dice_fp_cb(lv_event_t *e) { (void)e; s_dice_fp_full = !s_dice_fp_full; dice_refresh(); }

static void dice_key_cb(lv_event_t *e)
{
    int face = (int)(intptr_t)lv_event_get_user_data(e);
    kiss_dice_roll(face);
    dice_refresh();
}

static void dice_undo_cb(lv_event_t *e) { (void)e; kiss_dice_undo(); dice_refresh(); }

// Build the seed from the banked rolls. Same wipe discipline as tap_done_cb:
// entropy is seed material. The rolls stay in the module until take() consumes
// them, so this can be reached straight from the "same-y rolls" nudge without
// losing them.
static void dice_commit(void)
{
    unsigned need = s_count == 24 ? 32 : 16;
    uint8_t entropy[32];
    if (kiss_dice_take(entropy, need) == 0) {
        // Judge the digits one last time, BEFORE reset() drops them. This is
        // the only moment the raw rolls and the decision to keep them exist
        // together, and after the hash nothing can ever tell.
        // A flagged run can no longer reach here: DONE refuses it and KEEP GOING
        // is the way through. So the note this path writes is always "nothing
        // to say", and writing it is still what CLEARS a previous device's
        // verdict when a seed is rebuilt.
        kiss_setup_entropy_note(0);
        kiss_dice_reset(s_base);
        kiss_setup_entropy(entropy, need);
    } else {
        // Cannot happen once the floor is met, but never leave a dead button.
        ent_fail_screen();
    }
    kiss_wipe(entropy, sizeof entropy);
}

static void dice_screen_build(void);
static void dice_mode_cb(lv_event_t *e);
// KEEP GOING: back to the keypad WITH the rolls banked. This action is the whole
// point of the warning — the old samey screen's only way back went through
// dice_screen(), which reset the module and silently threw away fifty rolls.
static void dice_keep_cb(lv_event_t *e) { (void)e; dice_screen_build(); }

// The verdict screen. Replaces the samey nudge, which was a bare title,
// subtitle and two pills — the exact shape the BARE gate exists to refuse, and
// it survived only because no walk ever rendered it. The evidence leads: the
// same six columns from the keypad, so the owner is shown the shape being
// questioned rather than told about it.
static void dice_warn_screen(int verdict)
{
    mk_screen(tr(STR_W_DICE_WARN_T),
              tr(verdict == WD_Q_UNEVEN ? STR_W_DICE_UNEVEN_S
                                        : STR_W_DICE_PATTERN_S));
    lv_obj_t *card = wt_card(s_scr, SX(48), SY(104), SX(704), SY(92));
    for (int i = 0; i < 6; i++) s_dice_cnt[i] = NULL;
    // Two columns are centred in the 704 lane rather than left where six start:
    // a pair hard against the left edge reads as four that failed to draw.
#if KISS_NARROW
    // Scaled pitches, centred for both: the wide pixel pitches put four of a
    // die's six columns in the 422 card and a coin's second one half off it.
    int faces = dice_faces(), wpitch = faces == 2 ? SX(292) : SX(117);
    int wbw = dice_bar_w();
    dice_bars_make(card, faces, wbw,
                   (SX(704) - ((faces - 1) * wpitch + wbw)) / 2, wpitch, SY(24));
#else
    int faces = dice_faces(), wpitch = faces == 2 ? 292 : 117;
    int wbw = dice_bar_w();
    dice_bars_make(card, faces, wbw,
                   faces == 2 ? (SX(704) - (wpitch + wbw)) / 2 : SX(58), wpitch, SY(24));
#endif
    kiss_dice_q_t q;
    kiss_dice_judge(kiss_dice_digits(), kiss_dice_count(), kiss_dice_base(),
                    dice_need(), &q);
    dice_bars_set(&q);

    // The two claims as ROWS, under the evidence they are about. They were a
    // pair of wt_why_blocks -- two columns of grey with a rule down the side
    // of each -- which is the shape the whole device has now moved off. The
    // subtitle above already names WHAT the judge found, so a claim is one
    // line: the consequence, and the way out of it.
    //
    // The amber is on the MARK and nowhere else, which is wt_gate's own rule
    // for a screen an owner can still walk back from.
    wt_fact_t facts[2] = {
        { .cap = tr(STR_W_DICE_W1_H), .val = tr(STR_W_DICE_W1_B),
          .icon = LV_SYMBOL_WARNING,
          .icon_col = WT_WARN },
        { .cap = tr(STR_W_DICE_W2_H), .val = tr(STR_W_DICE_W2_B),
          .icon = LV_SYMBOL_LOOP },
    };
    wt_facts(s_scr, SY(232), facts, 2);

    // No USE ANYWAY. KEEP GOING keeps the right hand slot it already had, so
    // the muscle memory survives, and it is primary because it is the way
    // through: the rolls are all still banked, which is the whole reason
    // DICE_MAX is what it is. START OVER discards them, so it points back.
    wt_arrow_action(s_scr, tr(STR_W_START_OVER), true, false, SX(48), WT_ACTION_Y,
                    SX(330), false, method_dice_cb, NULL);
    wt_arrow_action(s_scr, tr(STR_W_DICE_MORE), false, true, SX(422), WT_ACTION_Y,
                    SX(330), true, dice_keep_cb, NULL);
}

static void dice_done_cb(lv_event_t *e)
{
    (void)e;
    // A run this judge does not believe was rolled does not become a seed.
    //
    // This used to warn and then honour a USE ANYWAY, on the argument that dice
    // entropy is the owner's and a device overriding it takes back the trust
    // root the path exists to hand over. The owner still owns it — KEEP GOING is
    // how they exercise that, and it keeps every roll already banked, so a
    // refusal is never a dead end for anyone actually rolling a die. What the
    // old shape really offered was one tap between a shape nobody rolled and a
    // wallet, at the one moment in the ritual an owner is least inclined to
    // read.
    //
    // The line stays at WD_RATE = 2050 and must not move to the promised 128
    // bits: the plug-in estimator reads ~3.6 bits low at fifty rolls, so a
    // 126 bit gate refuses about half of honest sessions. See kiss_dice_q.c.
    kiss_dice_q_t q;
    kiss_dice_judge(kiss_dice_digits(), kiss_dice_count(), kiss_dice_base(),
                    dice_need(), &q);
    if (kiss_dice_blocked(q.verdict)) {
        dice_warn_screen(q.verdict);
        return;
    }
    dice_commit();
}

// Rolls are discarded, the same as the taps and the typed words the other two
// methods drop on their way out. See ent_back_cb.
static void dice_back_cb(lv_event_t *e) { kiss_dice_reset(s_base); goto_method_cb(e); }

static void dice_screen_build(void)
{
    s_dice_tally = NULL; s_dice_done = NULL; s_dice_fp = NULL; s_dice_eye = NULL;
    s_dice_fp_full = false;
    for (int b = 0; b < DICE_BITS_N; b++) s_dice_bits[b] = NULL;
    s_dice_chip = NULL; s_dice_last_verdict = -1;
    s_dice_mode[0] = s_dice_mode[1] = NULL; s_dice_last_live = -1;
    for (int i = 0; i < 6; i++) { s_dice_fill[i] = NULL; s_dice_cnt[i] = NULL; }
    const int faces = dice_faces(), kw = dice_key_w(), pitch = dice_pitch();
    const bool coin = faces == 2;
    mk_screen(tr(coin ? STR_W_COIN_T : STR_W_DICE_T),
              tr(coin ? STR_W_COIN_S : STR_W_DICE_S));

    // The source chooser, on the title's row. It is here and not on the method
    // screen because a fourth choice row does not exist: WT_CHOICE_Y(3) is 402
    // and WT_CONTENT_BOTTOM is 398. The geometry is the first boot language
    // control's, moved up to 22 so its 44px clears the subtitle band at 66.
    wt_title_fit(s_scr, SX(436));
    for (int i = 0; i < 2; i++) {
        unsigned b = i ? 2u : 6u;
        const bool on = b == kiss_dice_base();
        // The tick is the selected state, and its slot is resident (opa 0
        // when off) so neither word moves when the choice changes hands.
        s_dice_mode[i] = wt_word_action(s_scr, LV_SYMBOL_OK,
                                        tr(i ? STR_W_COIN : STR_W_CHOOSE_DICE),
                                        true, on ? wt_accent() : WT_MUT,
                                        on, dice_mode_cb, (void *)(intptr_t)b);
        // On the title's own line on the 3.5in: at the scaled 16 the pair hung
        // halfway down to the subtitle and belonged to neither row.
        lv_obj_set_pos(s_dice_mode[i], SX(500) + i * SX(130), KISS_NARROW ? 7 : SY(24));
        lv_obj_set_style_opa(lv_obj_get_child(s_dice_mode[i], 0),
                             on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    }
#if KISS_NARROW
    // The pair packs against the right margin when the fixed x's would stack
    // it: TERNINGER is five letters longer than DICE, and MØNT's tick was
    // drawn over its last two. The title then fits to what the pair leaves,
    // the way it fit to 436 when the pair started there.
    {
        lv_obj_update_layout(s_dice_mode[0]);
        lv_obj_update_layout(s_dice_mode[1]);
        const int w0 = lv_obj_get_width(s_dice_mode[0]);
        const int w1 = lv_obj_get_width(s_dice_mode[1]);
        const int gap = SX(24);
        if (SX(500) + w0 + gap > SX(630) || SX(630) + w1 > SX(752)) {
            const int x1 = SX(752) - w1, x0 = x1 - gap - w0;
            lv_obj_set_x(s_dice_mode[0], x0);
            lv_obj_set_x(s_dice_mode[1], x1);
            wt_title_fit(s_scr, x0 - SX(48) - SX(24));
        }
    }
#endif

    s_dice_card = wt_card(s_scr, DICE_CARD_X, DICE_CARD_Y, DICE_CARD_W, DICE_CARD_H);

    // DECIDED: the dice keys are drawn in wt_accent() over WT_DIV troughs, not
    // in a hardcoded blue. They read stronger than the rest of the device only
    // because six large fills carry the same accent that is hairlines
    // everywhere else -- area against stroke, not a palette break. There is no
    // hardcoded colour in this file outside one dim amber.
    //
    // The keys, each directly over the column it feeds: six for a die, two for
    // a coin.
    //
    // A die's key is the FACE, because that is what is printed on the thing in
    // the owner's hand and it is also the character recorded. A coin has no
    // digits on it, and the keys used to say 0 and 1 -- which made the first
    // act of the flow an invented convention the owner had to hold in their
    // head for 128 taps, before they had done anything. They say HEADS and
    // TAILS now: nothing to decide, nothing to remember, and the words on the
    // keys are the words on the coin.
    //
    // The recorded character is still 0 and 1, so the preimage is still the bit
    // string. The mapping that makes it checkable does not live in anyone's
    // head either -- W_COIN_VERIFY_NOTE prints it directly above the hash, on
    // the one line written for the reader who is going to recompute it.
    for (int i = 0; i < faces; i++) {
        lv_obj_t *k = lv_button_create(s_dice_card);
        lv_obj_set_pos(k, DICE_KEY_X + i * pitch, DICE_KEY_Y);
        lv_obj_set_size(k, kw, DICE_KEY_H);
        lv_obj_add_event_cb(k, dice_key_cb, LV_EVENT_CLICKED, (void *)(intptr_t)(i + 1));
        lv_obj_t *lbl = lv_label_create(k);
        char d[2] = { (char)('1' + i), 0 };
        lv_label_set_text(lbl, coin ? tr(i ? STR_W_COIN_TAILS : STR_W_COIN_HEADS)
                                    : d);
        // The one character on the key IS the target, and at the button
        // default it sat lost in a 272px coin key. font34 is the biggest face
        // that clears the 60px key at both widths.
        lv_obj_set_style_text_font(lbl, wt_font34(), 0);
        lv_obj_center(lbl);
    }

    // the live histogram under the keys, one exact count under each column
    dice_bars_make(s_dice_card, faces, dice_bar_w(),
                   DICE_KEY_X + (kw - dice_bar_w()) / 2, pitch, DICE_BAR_TOP);
    for (int i = 0; i < faces; i++) {
        s_dice_cnt[i] = wt_lbl(s_dice_card, "0", DICE_KEY_X + i * pitch,
                               DICE_CNT_Y, wt_font23(), MUT_COL);
        lv_obj_set_width(s_dice_cnt[i], kw);
        lv_obj_set_style_text_align(s_dice_cnt[i], LV_TEXT_ALIGN_CENTER, 0);
    }

    s_dice_tally = wt_lbl(s_dice_card, "", SX(18), DICE_TALLY_Y, wt_font_mono28(), INK_COL);

    // the verdict chip (hidden until the floor) and the "?" that explains it
    s_dice_chip = wt_state_chip(s_dice_card, "", WARN_COL);
    lv_obj_add_flag(s_dice_chip, LV_OBJ_FLAG_HIDDEN);
    // Less the grow: the ring grows about the wide chip's centre, and its right
    // edge has to keep the chip's own margin from the card's, not half of it.
    wt_help_chip(s_dice_card, DICE_CARD_W - SX(44) - WT_HELP_CHIP_GROW,
                 DICE_TALLY_Y - 2, MUT_COL, dice_help_cb, NULL);

    // wt_note, not wt_lbl at font14. This is the sentence that tells a doubter
    // the number below is theirs to check, and it was set to the smallest face
    // on the device by hand, in a card with the room for two rungs more. The
    // helper takes the largest that fits the box, and because the box is 38
    // tall the FIT gate now fails the build if it ever lands back on font14.
    lv_obj_t *note = wt_note(s_dice_card,
                             tr(coin ? STR_W_COIN_VERIFY_NOTE
                                     : STR_W_DICE_VERIFY_NOTE),
                             SX(18), DICE_NOTE_Y, DICE_LANE, DICE_NOTE_H);
#if KISS_NARROW
    // The hash follows the note instead of a fixed row: one line in English,
    // two in the longer locales, and the card ends under whichever it used. A
    // fixed row had to be placed for two lines and left English a 19 px hole.
    lv_obj_update_layout(note);
    const int fp_y = DICE_NOTE_Y + lv_obj_get_height(note) + 4;
    lv_obj_set_height(s_dice_card,
                      fp_y + lv_font_get_line_height(wt_font_mono23()) + 8);
#else
    (void)note;
    const int fp_y = DICE_FP_Y;
#endif

    // live SHA256 fingerprint: first 8 bytes, tap to reveal all 64 hex. The
    // value the owner can reproduce on any offline machine to check the device.
    // The hash, at mono23. It was font14: a hex string is only useful if it can
    // be read off the glass against a laptop, and at 14 it could not be. 32 hex
    // (the 16 bytes a twelve word seed is made from) is 416px of the 668 lane,
    // so the revealed form still lands on one line.
    //
    // The eye is a SEPARATE label because the mono faces carry ASCII only --
    // gen_fonts.sh gives them no FontAwesome plane, so a symbol inside this
    // string would draw a placeholder box. It is the whole affordance: nothing
    // else on the screen said the line could be tapped, and a mark says it in
    // 21 locales for the cost of none.
    s_dice_eye = wt_lbl(s_dice_card, LV_SYMBOL_EYE_OPEN, SX(18), fp_y + SY(4),
                        wt_font23(), MUT_COL);
    s_dice_fp = wt_lbl(s_dice_card, "", SX(52), fp_y, wt_font_mono23(), INK_COL);
    lv_obj_set_width(s_dice_fp, DICE_LANE - SX(34));
    lv_label_set_long_mode(s_dice_fp, LV_LABEL_LONG_WRAP);
    lv_obj_add_flag(s_dice_fp, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_dice_fp, dice_fp_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_dice_eye, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_dice_eye, dice_fp_cb, LV_EVENT_CLICKED, NULL);
    // The eye is a 23px glyph beside a 23px line; without a click area it is a
    // 20px target on a screen whose other controls are 60 tall.
    lv_obj_set_ext_click_area(s_dice_eye, 14);

#if !KISS_NARROW
    // Not on the 3.5in. Scaled, the strip sat 50 px under the card's own bottom
    // edge and ran 640 px in a 386 lane, so it never drew; the card has no row
    // left for it, and the hash above says the same bytes in figures.
    for (int b = 0; b < DICE_BITS_N; b++) {
        lv_obj_t *c = lv_obj_create(s_dice_card);
        lv_obj_remove_style_all(c);
        lv_obj_set_pos(c, SX(18) + b * DICE_BITS_P, DICE_BITS_Y);
        lv_obj_set_size(c, DICE_BITS_P - 1, SY(14));
        lv_obj_set_style_radius(c, 1, 0);
        lv_obj_set_style_bg_color(c, WT_DIV, 0);
        lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_CLICKABLE);
        s_dice_bits[b] = c;
    }
#endif

    // action row (WT_ACTION_Y): CANCEL out on the left, UNDO in the middle,
    // DONE (disabled until the floor is met) in the corner. 160 + 200 + 200 =
    // 560 in the 704 lane, so the two gaps are 72 each: 48..208, 280..480,
    // 552..752.
    //
    // This row did NOT mirror when every other bar did. The corner is the way
    // out everywhere else, and here the way out is a one tap unconfirmed
    // discard of a hand rolled set -- the exact thing the corner rule exists to
    // keep out of a reflex tap. DONE keeps it instead: it is floor gated and
    // judge gated, so a stray tap there does nothing until the roll is real.
    // UNDO is 200, not the 140 it wore unmeasured: DESHACER, DESFAZER and
    // HOÀN TÁC all fell to font14 at 140, and the row has the slack.
    // 48, not the corner: dice_back_cb throws the whole roll set away on one
    // tap with no confirm. See the exemption in kiss_theme.h.
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(48), WT_ACTION_Y, SX(160),
                    false, dice_back_cb, NULL);
    wt_arrow_action(s_scr, tr(STR_W_DICE_UNDO), true, false, SX(280), WT_ACTION_Y,
                    SX(200), false, dice_undo_cb, NULL);
    s_dice_done = wt_arrow_action(s_scr, tr(STR_C_DONE), false, true, SX(552),
                                  WT_ACTION_Y, SX(200), true, dice_done_cb, NULL);
    dice_refresh();
}

static void dice_screen(void)
{
    kiss_dice_reset(s_base);
    dice_screen_build();
}

// The source chooser. It only ever fires with the buffer empty (dice_refresh
// greys it otherwise), so the reset inside dice_screen throws nothing away.
static void dice_mode_cb(lv_event_t *e)
{
    unsigned base = (unsigned)(intptr_t)lv_event_get_user_data(e);
    if (base == s_base) return;
    s_base = base;
    dice_screen();
}

static void entropy_screen(void)
{
    mk_screen2(tr(STR_W_RAND_T), tr(STR_W_RAND_S));
    s_ent_bar1 = s_ent_bar2 = s_ent_state = s_ent_dot = s_ent_capture = NULL;
    s_ent_c1 = s_ent_c2 = s_ent_c3 = s_ent_cr = NULL;
    // The widgets above are gone, so what ent_ui_sync last painted is gone with
    // them. Forgetting this is how a "nothing changed" guard turns into a meter
    // that never fills on the second visit: the screen is rebuilt on retry and
    // on every capture, and a surviving cache would match the new empty bar and
    // decline to draw anything.
    s_ent_last_pct = s_ent_last_key = s_ent_last_ready = -1;

    // Left: the frame the preview lands in. The same viewfinder the scan screen
    // uses, so the two camera screens are one object to the eye: a filled panel
    // rather than an empty outline, with the bracket corners outside the rect
    // where the video cannot cover them.
    wt_viewfinder(s_scr, ENT_CAM_X, ENT_CAM_Y, ENT_CAM_W, ENT_CAM_H);

    // Readiness, under the preview: a 9px dot and one line. This replaces the
    // on-video bar as the cue a holder waits on.
    s_ent_dot = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_ent_dot);
#if KISS_NARROW
    // Under the corner marks, not through them: the scaled 5 px put the line's
    // capitals on the lower marks' strokes. The dot centres on its first line.
    const int ent_state_y = ENT_CAM_Y + ENT_CAM_H + 9;
    lv_obj_set_pos(s_ent_dot, ENT_CAM_X, ent_state_y + 6);
#else
    const int ent_state_y = ENT_CAM_Y + ENT_CAM_H + SY(8);
    lv_obj_set_pos(s_ent_dot, ENT_CAM_X, ENT_CAM_Y + ENT_CAM_H + SY(14));
#endif
    lv_obj_set_size(s_ent_dot, SX(9), SX(9));
    lv_obj_set_style_radius(s_ent_dot, SX(100), 0);
    lv_obj_set_style_bg_color(s_ent_dot, WT_EDGE, 0);
    lv_obj_set_style_bg_opa(s_ent_dot, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_ent_dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_ent_dot, LV_OBJ_FLAG_SCROLLABLE);
    s_ent_state = wt_lbl(s_scr, tr(STR_W_ENT_LOW), ENT_CAM_X + SX(18),
                         ent_state_y, wt_font14(), MUT_COL);
    lv_obj_set_width(s_ent_state, ENT_CAM_W - SX(18));
    lv_label_set_long_mode(s_ent_state, LV_LABEL_LONG_WRAP);

    // Right: the two sources, then the equation.
    lv_obj_t *card1 = NULL;
    s_ent_bar1 = ent_card(ENT_SRC_Y, STR_W_ENT_SRC1_CAP, STR_W_ENT_SRC1_NOTE,
                          false, &card1);
    s_ent_bar2 = ent_card(ENT_SRC_Y + ENT_CARD_H + ENT_SRC_GAP, STR_W_ENT_SRC2_CAP,
                          STR_W_ENT_SRC2_NOTE, true, NULL);

    // 1 + 2 + 3 -> 12 WORDS, in a CARD, with the "?" in that card's own top
    // right corner. Both halves of that matter. The chips used to float on the
    // page and the "?" sat further right again at (752, 66) with the word WHY
    // beside it, which is the arrangement kiss_scan.c already learned not to
    // ship: a help affordance in the gutter belongs to nothing, so a reader has
    // to guess what it explains. Boxed with the diagram, it is that diagram's
    // footnote and nothing else, and it is the shape the PSBT and glossary "?"
    // marks already wear.
    //
    // 336..392, under the two 96-tall source cards (which end at 328) and clear
    // of WT_CONTENT_BOTTOM at 398.
    lv_obj_t *eqc = wt_card(s_scr, ENT_COL_X,
                            ENT_SRC_Y + 2 * ENT_CARD_H + 2 * ENT_SRC_GAP,
                            ENT_COL_W, ENT_EQ_H);
    wt_help_chip(eqc, ENT_COL_W - SX(42) - WT_HELP_CHIP_GROW, SY(13), MUT_COL,
                 ent_mix_help_cb, NULL);   // less the grow: see the dice card's

    // A flex column parent, because wt_diagram_row takes its y from the layout.
    // Width stops short of the chip so a long translated result chip cannot
    // centre itself underneath it.
    lv_obj_t *eq = lv_obj_create(eqc);
    lv_obj_remove_style_all(eq);
    lv_obj_set_pos(eq, 0, 0);
    lv_obj_set_size(eq, ENT_COL_W - SX(46), ENT_EQ_H);
    lv_obj_set_flex_flow(eq, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(eq, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(eq, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(eq, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *row = wt_diagram_row(eq);
    // Every chip is built inert and lit by ent_ui_sync, so no state is painted
    // here that the screen has not actually reached.
    s_ent_c1 = wt_chip(row, "1", false);
    lv_obj_t *op1 = wt_diagram_op(row, "+");
    s_ent_c2 = wt_chip(row, "2", false);
    wt_diagram_op(row, "+");
    s_ent_c3 = wt_chip(row, "3", false);
    wt_diagram_op(row, LV_SYMBOL_RIGHT);
    s_ent_cr = wt_chip(row, tr(STR_W_ENT_RESULT), false);

    // The audit lives in Settings, and only there. It sat in this action row
    // twice: originally, then again for one commit as an optional eye-pill
    // door -- withdrawn both times, first because the wizard must not hold a
    // 0.5MB card write, then because the owner chose a wizard with nothing
    // extra at the most sensitive moment. The WHY THREE SOURCES card names
    // the doubt; Settings holds the answer.
#ifdef SIMULATOR
    (void)card1; (void)op1;   // the sim has no camera-failure branch to strike
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_EXIT_X,
                    WT_ACTION_Y, SX(140), true, goto_choose_cb, NULL);
    s_ent_capture = wt_arrow_action(s_scr, tr(STR_W_ENT_CAPTURE), false, true,
                                    WT_ACT_X, WT_ACTION_Y, SX(300), false,
                                    sim_entropy_cb, NULL);
    // The sim has no camera and no meter, so the walk would see a permanently
    // disabled CAPTURE. Show the ready state: it is the one the scripted
    // tap exercises, and the frame the docs publish.
    ent_ui_sync(100, ENT_R_OK);
#else
    // Rect BEFORE start: set_preview_rect pins and blanks the framebuffer both
    // the video and LVGL will share, so it has to happen before the first frame
    // arrives rather than after.
    camera_spike_set_preview_rect(ENT_CAM_X, ENT_CAM_Y, ENT_CAM_W, ENT_CAM_H);
    if (camera_entropy_start()) {
        lv_obj_add_flag(s_scr, LV_OBJ_FLAG_CLICKABLE);   // any tap = capture try
        lv_obj_add_event_cb(s_scr, ent_tap_cb, LV_EVENT_CLICKED, NULL);
        if (!s_ent_tmr) s_ent_tmr = lv_timer_create(ent_poll_cb, 80, NULL);
        s_ent_capture = wt_arrow_action(s_scr, tr(STR_W_ENT_CAPTURE), false,
                                        true, WT_ACT_X, WT_ACTION_Y, SX(300),
                                        false, ent_tap_cb, NULL);
        ent_ui_sync(0, camera_entropy_reason());
    } else {
        // The camera failed. The preview column carries the error.
        mk_lbl(tr(STR_C_CAM_UNAVAIL), ENT_CAM_X + SX(14), ENT_CAM_Y + SY(100),
               wt_font23(), STOP_COL);
        mk_lbl(camera_spike_status(), ENT_CAM_X + SX(14), ENT_CAM_Y + SY(134),
               wt_font14(), MUT_COL);

        // And the rest of the screen stops promising a source it will not
        // deliver. This screen used to leave all of it standing: SOURCE 1 still
        // offering "leaves, gravel, a shuffled deck" over a bar that could
        // never fill, the equation still reading 1 + 2 + 3, and -- worst of the
        // three -- the readiness line still telling the owner to point at
        // something busier, directly under the words CAMERA UNAVAILABLE. An
        // owner who had just been shown WHY THREE SOURCES was left to work out
        // on their own that they were down to two.
        //
        // Said with marks rather than a sentence, which is also what keeps it
        // free: striking the card and dropping the chip needs no new string, so
        // no locale gains a glyph over it. The equation reads 2 + 3 -> 12 WORDS,
        // which is the whole message and is already the screen's own idiom.
        if (card1) lv_obj_set_style_opa(card1, LV_OPA_40, 0);
        if (s_ent_c1) { lv_obj_delete(s_ent_c1); s_ent_c1 = NULL; }
        if (op1) lv_obj_delete(op1);
        // Readiness belongs to a meter that will never move. The dot and its
        // line go together: half of a cue is a rendering fault, not a cue.
        if (s_ent_state) { lv_obj_delete(s_ent_state); s_ent_state = NULL; }
        if (s_ent_dot)   { lv_obj_delete(s_ent_dot);   s_ent_dot   = NULL; }

        // A dead camera must not be a dead device: sources 2 and 3 are still
        // there, so the seed loses a source rather than the device losing its
        // only path to a wallet. CAPTURE goes straight to the taps.
        s_ent_capture = wt_arrow_action(s_scr, tr(STR_W_ENT_CAPTURE), false,
                                        true, WT_ACT_X, WT_ACTION_Y, SX(300),
                                        false, tap_only_cb, NULL);
    }
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_EXIT_X,
                    WT_ACTION_Y, SX(140), true, ent_back_cb, NULL);
#endif
}

// ---- restore: letter keyboard + wordlist autocomplete ----
#if KISS_NARROW
// CANCEL throws every typed word away with no second question, and as a full
// width bottom row it sat one 6 px gap under all eight keys a thumb types on
// above it, backspace included. On the 3.5in it takes the left quarter of its
// row, under z and x -- the two rarest first letters in the list, x starting
// none -- and the rest of the row is a hidden, disabled key: dead glass under
// c to backspace, where a slipped press does nothing at all.
#define RESTORE_GAP "gap"
#define RESTORE_ID_CANCEL 27
#define RESTORE_ID_GAP    28
#endif
static const char *RESTORE_MAP[] = {
    "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
    "a", "s", "d", "f", "g", "h", "j", "k", "l", "\n",
    "z", "x", "c", "v", "b", "n", "m", LV_SYMBOL_BACKSPACE, "\n",
#if KISS_NARROW
    "CANCEL", RESTORE_GAP, "",
#else
    "CANCEL", "",
#endif
};

static void restore_refresh(void)
{
    char buf[96];   // ru "слово %d из %d" + typed prefix overflowed 48
    snprintf(buf, sizeof buf, tr(STR_W_WORD_N_FMT), s_nw + 1, entry_target(), s_prefix);
    lv_label_set_text(s_word_lbl, buf);
    const char *sug[3] = {0};
    int n = s_prefix[0] ? kiss_seed_suggest(s_prefix, sug, 3) : 0;
    for (int i = 0; i < 3; i++) {
        lv_obj_t *lbl = lv_obj_get_child(s_sug[i], 0);
        if (i < n) {
            lv_label_set_text(lbl, sug[i]);
            lv_obj_clear_flag(s_sug[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_sug[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void restore_accept_cb(lv_event_t *e)
{
    lv_obj_t *act = lv_event_get_current_target(e);
    const char *w = lv_label_get_text(lv_obj_get_child(act, 0));
    if (s_nw < 0 || s_nw >= (int)(sizeof s_w / sizeof s_w[0])) return;
    snprintf(s_w[s_nw], sizeof s_w[s_nw], "%s", w);
    s_nw++;
    s_prefix[0] = 0;
    if (s_nw >= entry_target()) {
        if (s_cards) { cards_cksum_open(); return; }   // the picker owns the last word
        if (s_verify) verify_finish();     // check the paper, don't stage a seed
        else store_and_finish();
        return;
    }
    restore_refresh();
}

static void restore_kb_cb(lv_event_t *e)
{
    lv_obj_t *kb = lv_event_get_target(e);
    uint32_t id = lv_buttonmatrix_get_selected_button(kb);
    const char *txt = lv_buttonmatrix_get_button_text(kb, id);
    if (!txt) return;
    if (strcmp(txt, tr(STR_C_CANCEL)) == 0) {
        if (s_verify) { verify_finish_exit(); return; }   // verify: back to the wallet
        wipe_state();
        // Cancelling word entry drops the staged storage mode too, not only the
        // words. wipe_state() clears the word buffer; the mode answer lives in
        // kiss_seed.c and needs its own discard, exactly as cancel_cb does.
        // Without this, RESTORE -> pick a non-default mode -> type -> CANCEL
        // leaves that mode staged for the next setup or login to inherit -- the
        // uncommitted-mode leak the storage layer is built to prevent.
        kiss_seed_discard();
        choose_screen();
        return;
    }
    size_t pl = strlen(s_prefix);
    if (strcmp(txt, LV_SYMBOL_BACKSPACE) == 0) {
        if (pl) {
            s_prefix[pl - 1] = 0;
        } else if (s_nw > 0) {
            // Empty field: step back a WORD. Backspace at the start of a field
            // going to the previous field is what every keyboard the owner has
            // ever used does, so it needs no control and no label.
            //
            // Without it one typo meant retyping all twelve, and the screen it
            // hurts most is the backup rehearsal -- the optional step that
            // proves the paper works. Making the only way out of a slip
            // "start over" is how an owner learns to skip it.
            //
            // The word comes back as the prefix rather than vanishing, so the
            // suggestions reopen on what was typed and it can be corrected or
            // deleted a letter at a time.
            s_nw--;
            snprintf(s_prefix, sizeof s_prefix, "%s", s_w[s_nw]);
            s_w[s_nw][0] = 0;
        }
    } else if (strlen(txt) == 1 && pl + 1 < sizeof s_prefix) {
        s_prefix[pl] = txt[0];
        s_prefix[pl + 1] = 0;
    }
    restore_refresh();
}

static void restore_screen(void)
{
    // START OVER comes back here too: the words just refused, their indices
    // and their repairs go now, not when the wizard closes.
    s_nw = 0;
    kiss_wipe(s_w, sizeof s_w);
    kiss_wipe(s_cidx, sizeof s_cidx);
    kiss_wipe(s_prefix, sizeof s_prefix);
    slips_forget();
    RESTORE_MAP[30] = tr(STR_C_CANCEL);   // slot 30 = the CANCEL key (localized)
    mk_screen(s_cards  ? tr(STR_W_CARDS_T)
            : s_verify ? tr(STR_W_VERIFY_T) : tr(STR_W_RESTORE_T),
              s_verify ? tr(STR_W_VERIFY_S)
                       : tr(STR_W_RESTORE_S));

#if KISS_NARROW
    // The 3.5in's keys take the height, so the word and its suggestions close
    // up above them: the word on the content line under the subtitle, the
    // suggestions 4 px under it at 34 tall, and the keyboard from 128. Scaled,
    // this block ran to 140 and left four rows of 35 px keys under it.
    s_word_lbl = mk_lbl("", SX(48), SY(96), wt_font28(), INK_COL);
#else
    s_word_lbl = mk_lbl("", SX(48), SY(108), wt_font28(), INK_COL);
#endif

    // Bare words, the way every phone keyboard offers its suggestions. No
    // mark, so the word label keeps child index 0 for the accept callback
    // and the updater above.
    //
    // THE KEYBOARD'S OWN RUNG. wt_word_action sets chrome23 in a 40px box,
    // which is smaller than the letters on the keys below it -- and these are
    // the targets a thumb has to hit to accept a word, not to type one.
    // Reported from the bench as hard to tap, which is what it was: a 23px
    // word in a 40px box under a font28 keyboard.
    for (int i = 0; i < 3; i++) {
        s_sug[i] = wt_word_action(s_scr, NULL, "", true, wt_accent(), true,
                                  restore_accept_cb, NULL);
        lv_obj_set_style_text_font(lv_obj_get_child(s_sug[i], 0),
                                   wt_font28(), 0);
        lv_obj_set_height(s_sug[i], KISS_NARROW ? 34 : SY(54));
        lv_obj_set_ext_click_area(s_sug[i], 14);
        lv_obj_set_pos(s_sug[i], SX(48) + i * SX(250), KISS_NARROW ? 90 : SY(156));
        lv_obj_add_flag(s_sug[i], LV_OBJ_FLAG_HIDDEN);
    }

    lv_obj_t *kb = lv_buttonmatrix_create(s_scr);
    lv_buttonmatrix_set_map(kb, RESTORE_MAP);
#if KISS_NARROW
    // 128 to the glass's bottom edge, with 2 px of pad and 5 px gaps: rows of
    // 43 px from 35, and 43 px keys across the top row from 42.
    lv_buttonmatrix_set_button_width(kb, RESTORE_ID_CANCEL, 5);
    lv_buttonmatrix_set_button_width(kb, RESTORE_ID_GAP, 15);
    lv_buttonmatrix_set_button_ctrl(kb, RESTORE_ID_GAP,
                                    LV_BUTTONMATRIX_CTRL_HIDDEN |
                                    LV_BUTTONMATRIX_CTRL_DISABLED);
    lv_obj_set_size(kb, SCREEN_W, SCREEN_H - 128);
    lv_obj_set_pos(kb, 0, 128);
    lv_obj_set_style_bg_color(kb, BG_COL, 0);
    lv_obj_set_style_border_width(kb, 0, 0);
    lv_obj_set_style_pad_all(kb, 2, 0);
    lv_obj_set_style_pad_gap(kb, 5, 0);
#else
    lv_obj_set_size(kb, SCREEN_W, SY(250));
    lv_obj_set_pos(kb, 0, SY(224));
    lv_obj_set_style_bg_color(kb, BG_COL, 0);
    lv_obj_set_style_border_width(kb, 0, 0);
    lv_obj_set_style_pad_all(kb, SX(6), 0);
    lv_obj_set_style_pad_gap(kb, 6, 0);
#endif
    lv_obj_set_style_bg_color(kb, KEY_COL, LV_PART_ITEMS);
    lv_obj_set_style_text_color(kb, INK_COL, LV_PART_ITEMS);
    lv_obj_set_style_text_font(kb, wt_font28(), LV_PART_ITEMS);
    lv_obj_set_style_shadow_width(kb, 0, LV_PART_ITEMS);
    lv_obj_set_style_radius(kb, SX(8), LV_PART_ITEMS);
    lv_obj_set_style_border_width(kb, 0, LV_PART_ITEMS);
    lv_obj_add_event_cb(kb, restore_kb_cb, LV_EVENT_VALUE_CHANGED, NULL);
    kiss_keys_attach(kb, false);
    restore_refresh();
}

// ---- cards (BLIND DRAW): the owner's words, the device's checksum ----
// The creation mode with no machine randomness in the seed: 11 or 23 words
// drawn blind from the cut up word list, typed on the restore keyboard above,
// then a last word picked from the checksum valid candidates. That word joins s_w
// and the flow rejoins words_screen -> quiz -> store like every other mode.
// See design/specs/2026-08-04-cards-lastword-design.md

static void cards_cancel_cb(lv_event_t *e)
{
    (void)e;
    bool load = s_load;      // wipe_state clears it, and it decides where back is
    wipe_state();
    // Same discard the restore keyboard's CANCEL does: the staged storage
    // mode must not outlive the words it was staged for.
    kiss_seed_discard();
    // The blind draw only ever runs at first boot, so this used to be one
    // destination. The refusal above it can be reached from an AMNESIC load,
    // which has its own door and no choose screen behind it.
    if (load) load_screen_fwd();
    else      choose_screen();
}

static void cards_start_cb(lv_event_t *e)   { (void)e; restore_screen(); }
static void cards_pick_go_cb(lv_event_t *e) { (void)e; cards_pick_screen(); }

// What the owner is actually being asked to do, in three marks. None of it can
// be read off the equation card above: that the list is public and the same
// 2048 words in every wallet, that the secret is WHICH ones a blind pick lands
// on, and that the last word is arithmetic rather than a choice. The SHUFFLE
// mark earns its place on this line and not on the method row, because here it
// labels one step -- mixing the pieces -- instead of the whole mode.
//
// Index paired with the three lines of STR_W_CARDS_HELP_B: explain_grid counts
// the newlines and reads this array in step, so a locale shipping four lines
// would read past the end. Every locale ships three.
static const char *const CARDS_HELP_ICONS[] = {
    LV_SYMBOL_LIST,
    LV_SYMBOL_SHUFFLE,
    LV_SYMBOL_OK,
};

static void cards_help_cb(lv_event_t *e)
{
    (void)e;
    wt_explain_t x = {
        .title  = tr(STR_W_CARDS_HELP_T),
        .icon   = LV_SYMBOL_LIST,
        .body   = tr(STR_W_CARDS_HELP_B),
        .ok_txt = tr(STR_C_OK),
        .mode   = WT_GRID_ICONS,
        .icons  = CARDS_HELP_ICONS,
        .icons_count = sizeof CARDS_HELP_ICONS / sizeof CARDS_HELP_ICONS[0],
    };
    wt_explain_open(s_scr, &x);
}

static void cards_intro_screen(void)
{
    mk_screen(tr(STR_W_CARDS_T), tr(STR_W_CARDS_S));

    // The draw as an equation: 11 + 1 -> 12. Numerals, so the card reads in
    // every locale; the accent sits on the 1 the device contributes. Same
    // 128..212 band as the backup check and passphrase intros.
    lv_obj_t *card = wt_card(s_scr, SX(48), SY(128), SX(704), SY(64));
    lv_obj_t *col = lv_obj_create(card);
    lv_obj_remove_style_all(col);
    lv_obj_set_pos(col, 0, 0);
    // 46 narrower than the card so a locale with wider numerals cannot centre
    // the equation underneath the "?" in the corner. Same reservation the
    // entropy screen's equation card makes for the same chip.
#if KISS_NARROW
    // The card's own height on the 3.5in: centred in a column 14 px taller
    // than the card, the chips' underlines sat 2 px off its bottom border.
    lv_obj_set_size(col, SX(704) - SX(46), SY(64));
#else
    lv_obj_set_size(col, SX(704) - SX(46), SY(84));
#endif
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *row = wt_diagram_row(col);
    char n1[16], n2[16];   // 16: device gcc sizes %d for a full int
    snprintf(n1, sizeof n1, "%d", s_count - 1);
    snprintf(n2, sizeof n2, "%d", s_count);
    wt_chip(row, n1, false);
    wt_diagram_op(row, "+");
    wt_chip(row, "1", true);
    wt_diagram_op(row, LV_SYMBOL_RIGHT);
    wt_chip(row, n2, false);

    // The mark sits in the corner of the thing it answers, which is what the
    // rest of the device does. The equation says 11 + 1 -> 12 without saying
    // where the 11 come from or why the device gets the 1; that is what opens
    // from here.
    // Centred on the equation's line on the 3.5in rather than 8 px from the top.
    wt_help_chip(card, SX(704) - SX(44) - WT_HELP_CHIP_GROW, KISS_NARROW ? 12 : SY(12),
                 MUT_COL, cards_help_cb, NULL);   // less the grow: see the dice card's

    // How the draw is made, and the one way it stops being a draw -- as rows
    // under the equation, the same shape every explainer on the device wears
    // now. The third row is the standard's own word for what a draw produces.
    {
        wt_fact_t facts[3] = {
            { .cap = tr(STR_W_CARDS_W1_H), .val = tr(STR_W_CARDS_W1_B),
              .icon = LV_SYMBOL_SHUFFLE },
            { .cap = tr(STR_W_CARDS_W2_H), .val = tr(STR_W_CARDS_W2_B),
              .icon = LV_SYMBOL_WARNING, .icon_col = WT_WARN },
            { .cap = tr(STR_G_TECHNICAL), .val = tr(STR_T_RNG_TERM),
              .icon = LV_SYMBOL_LIST },
        };
        wt_facts(s_scr, SY(220), facts, 3);
    }

    // Back to the METHOD chooser, not the count screen: cards makes 12 and no
    // longer passes through it.
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_EXIT_X,
                    WT_ACTION_Y, SX(140), true, goto_method_cb, NULL);
    wt_arrow_action(s_scr, tr(STR_W_TYPE_MY_WORDS), false, true, WT_ACT_X,
                    WT_ACTION_Y, SX(300), false, cards_start_cb, NULL);
}

// ---- the draw, drawn ----
// One bar per typed word, height from where that word sits in the 2048 word
// list. A blind draw is a jagged skyline, a sorted draw climbs, and a deck
// nobody shuffled draws a flat line. Same argument as the dice histogram: show
// the shape being questioned rather than describing it, which is also what
// clears the BARE gate on both screens below.
//
// No text at all, so it is identical in all 21 locales. A photograph of it
// narrows each index to about six bits, which is strictly less than the same
// observer gets three taps later on words_screen, where every word is spelled
// out — so this is not a new exposure class and carries no mitigation.
#define CARDS_BAR_W  SX(14)
#define CARDS_BAR_H  SY(64)
static void cards_bars_make(lv_obj_t *card, lv_color_t col)
{
    if (s_nw < 2) return;
    int usable = SX(704) - SX(36) - CARDS_BAR_W;
    int pitch = usable / (s_nw - 1);
    for (int i = 0; i < s_nw; i++) {
        lv_obj_t *b = lv_obj_create(card);
        lv_obj_remove_style_all(b);
        // +4 so index 0 still draws a visible stub rather than nothing.
        int h = 4 + (int)((uint32_t)s_cidx[i] * (CARDS_BAR_H - 4) / 2047);
        lv_obj_set_pos(b, SX(18) + i * pitch, SY(14) + (CARDS_BAR_H - h));
        lv_obj_set_size(b, CARDS_BAR_W, h);
        lv_obj_set_style_bg_color(b, col, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(b, LV_OBJ_FLAG_CLICKABLE);
    }
    // The midline, drawn last so it crosses the bars: half the list. A draw
    // that never crosses it came off one end of the deck.
    lv_obj_t *tick = lv_obj_create(card);
    lv_obj_remove_style_all(tick);
    lv_obj_set_pos(tick, SX(18), SY(14) + CARDS_BAR_H / 2);
    lv_obj_set_size(tick, usable + CARDS_BAR_W, 1);
    lv_obj_set_style_bg_color(tick, WT_DIV, 0);
    lv_obj_set_style_bg_opa(tick, LV_OPA_COVER, 0);
}

// The subtitle and the "why it matters" body both turn on which rule fired.
static int cards_sub_key(void)
{
    switch (s_cq.verdict) {
        case WC_Q_SAME:    return STR_W_CARDS_SAME_S;
        case WC_Q_PERIOD:  return STR_W_CARDS_PERIOD_S;
        case WC_Q_CLUSTER: return STR_W_CARDS_CLUST_S;
        case WC_Q_SORTED:  return STR_W_CARDS_SORTED_S;
        default:           return STR_W_CARDS_DUP_S;
    }
}

static int cards_why_key(void)
{
    switch (s_cq.verdict) {
        case WC_Q_CLUSTER: return STR_W_CARDS_CLUST_B;
        case WC_Q_SORTED:  return STR_W_CARDS_SORTED_B;
        case WC_Q_DUP:     return STR_W_CARDS_DUP_B;
        default:           return STR_W_CARDS_BLOCK_B;   // SAME and PERIOD
    }
}

// A retype is a fresh draw, not an edit, so the old words go before the
// keyboard opens and a half finished retype cannot leave a stale word behind
// s_nw. wipe_state() is the wrong tool here: it clears s_cards and would drop
// the flow out of cards mode entirely.
static void cards_retype_cb(lv_event_t *e)
{
    (void)e;
    memset(s_w, 0, sizeof s_w);
    memset(s_cidx, 0, sizeof s_cidx);
    memset(s_prefix, 0, sizeof s_prefix);
    s_nw = 0;
    s_cq = (kiss_cards_q_t){0};
    restore_screen();
}

// The two verdict screens. Same geometry, one difference that is the whole
// point: the warn has a way past and the block does not.
// One screen, two titles. Every verdict refuses now, so `blocked` is gone with
// the pill it used to choose: the only difference left between a SAME and a
// SORTED draw is what the screen is called and what colour the evidence is.
static void cards_verdict_screen(int title, lv_color_t col)
{
    mk_screen(tr(title), tr(cards_sub_key()));

    lv_obj_t *card = wt_card(s_scr, SX(48), SY(104), SX(704), SY(92));
    cards_bars_make(card, col);

    // Reusing the dice pair's captions: already parallel, already translated,
    // and kiss_info.c reuses a dice title off the dice path for the same
    // reason. The MARK carries the verdict's colour; the fix keeps the accent.
    wt_fact_t facts[2] = {
        { .cap = tr(STR_W_DICE_W1_H), .val = tr(cards_why_key()),
          .icon = LV_SYMBOL_WARNING, .icon_col = col },
        { .cap = tr(STR_W_DICE_W2_H), .val = tr(STR_W_CARDS_FIX_B),
          .icon = LV_SYMBOL_SHUFFLE },
    };
    wt_facts(s_scr, SY(224), facts, 2);

    // CANCEL leaves, START OVER is the way through and takes the corner.
    wt_arrow_action(s_scr, tr(STR_C_CANCEL), true, false, SX(48), WT_ACTION_Y,
                    SX(330), false, cards_cancel_cb, NULL);
    wt_arrow_action(s_scr, tr(STR_W_START_OVER), false, true, SX(422),
                    WT_ACTION_Y, SX(330), true, cards_retype_cb, NULL);
}

// A restore that did not work out, and there is exactly one of these however it
// failed. It used to be two: this screen for a broken checksum, and a separate
// one for words that carry no secret -- which borrowed the blind draw's title
// and put a THIRD "CHECK YOUR WORDS" in the product. The owner could not tell
// them apart, which is the whole argument for one screen with two reasons.
//
// `degenerate` is the second reason: the words are valid BIP39 and still have
// nothing in them. It brings its own evidence, the same index bars the blind
// draw's refusal draws, because s_cidx is already filled by the gate in
// store_and_finish -- and a claim about the owner's words should show them.
// Pen slips the broken checksum can be mended by (kiss_seed_slips): one word
// written as its look alike twin, which breaks the checksum 15 times in 16.
// Tapping one puts that twin in and carries on, exactly as if it was typed.
// Every repair stays in reach: the screen shows them 3 at a time with MORE,
// searching again from the page's first (kiss_seed_slips_from), because the
// right one can be any of them ("wage" in sim/test_seed.c has four, the right
// one last). A row exists only when its word and its code were both made,
// and a pick takes the word that row showed.
static kiss_slip_t s_slips[KISS_SLIP_PAGE];   // the page on screen
static int s_nslip;                // how many repairs there are in all
static int s_slip_page;            // which page is on screen

static void slips_forget(void)
{
    kiss_wipe(s_slips, sizeof s_slips);
    s_nslip = 0;
    s_slip_page = 0;
}

static int slips_on_page(void)
{
    return kiss_slip_on_page(s_nslip, s_slip_page);
}

// The rows spell seed words: hidden first, so no frame draws them half
// zeroed, then their text zeroed before LVGL frees it.
static void slip_rows_scrub(void)
{
    if (!s_scr) return;
    lv_obj_add_flag(s_scr, LV_OBJ_FLAG_HIDDEN);
    wt_label_scrub(s_scr);
}

static void slip_pick_cb(lv_event_t *e)
{
    const int k = (int)(intptr_t)lv_event_get_user_data(e);
    // A row of the page on show, not one retired with an earlier page: the
    // slot number alone would address the new page's row.
    if (!wt_obj_within(lv_event_get_current_target(e), s_scr)) return;
    if (k < 0 || k >= slips_on_page()) return;
    const char *w = kiss_lastword_word(s_slips[k].word);
    if (!w || s_slips[k].pos >= s_nw) return;
    snprintf(s_w[s_slips[k].pos], sizeof s_w[0], "%s", w);
    slip_rows_scrub();
    slips_forget();
    store_and_finish();
}

// Fills s_slips with page `page` and says how many repairs there are in all.
// Restore only (the paper check, s_verify, compares against the open keys
// instead), and only for words that fail the checksum: a refusal of valid
// words is not a slip on the paper.
static int slips_find(int page)
{
    const int total = s_nslip;          // where a later page starts
    slips_forget();
    if (!s_restore || s_verify || s_cards)
        return 0;
    char m[WSEED_MAX_MNEMONIC];
    join_words(m, sizeof m);
    if (page > 0 && total <= 0) page = 0;
    int n = kiss_seed_validate(m) == 0 ? 0
          : kiss_seed_slips_from(m, kiss_slip_skip(total, page), s_slips,
                                 KISS_SLIP_PAGE);
    if (page > 0 && n != total) {       // not the search the pages came from
        kiss_wipe(s_slips, sizeof s_slips);
        page = 0;
        n = kiss_seed_slips_from(m, 0, s_slips, KISS_SLIP_PAGE);
    }
    kiss_wipe(m, sizeof m);
    s_nslip = n < 0 ? 0 : n;
    s_slip_page = page;
    return s_nslip;
}

// SEARCH BY FINGERPRINT took seed words: they go in place of the typed ones and on
// the way a repair goes, so the degenerate gate and the staging judge them.
// Taken whenever the seed words fit: store_and_finish says itself what came
// of them, on the setup screens under the search.
static bool find_found(const char *m)
{
    if (!s_restore || s_verify || s_cards) return false;
    char w[24][sizeof s_w[0]] = {{0}};   // copied whole: nothing stale rides along
    int n = 0;
    bool fits = true;
    for (const char *p = m; *p;) {
        while (*p == ' ') p++;
        if (!*p) break;
        size_t l = 0;
        while (p[l] && p[l] != ' ') l++;
        if (n == 24 || l >= sizeof w[0]) { fits = false; break; }
        memcpy(w[n], p, l);
        w[n][l] = 0;
        n++;
        p += l;
    }
    const bool take = fits && n == s_nw;
    if (take) {
        memcpy(s_w, w, sizeof w < sizeof s_w ? sizeof w : sizeof s_w);
        slip_rows_scrub();
        slips_forget();
        store_and_finish();
    }
    kiss_wipe(w, sizeof w);
    return take;
}

static void find_cb(lv_event_t *e)
{
    if (!wt_obj_within(lv_event_get_current_target(e), s_scr)) return;
    char m[WSEED_MAX_MNEMONIC];
    join_words(m, sizeof m);
    kiss_fpfind_open(m, find_found, NULL);
    kiss_wipe(m, sizeof m);
}

// Restore only, as the repairs are: the paper check compares against the
// open keys, and drawn or decrypted seed words have no paper to search for.
static void find_row(int y)
{
    if (!s_restore || s_verify || s_cards) return;
    lv_obj_t *f = wt_word_action(s_scr, LV_SYMBOL_RIGHT, tr(STR_W_FIND_ACT), false,
                                 WT_INK, true, find_cb, NULL);
    lv_obj_set_pos(f, SX(48), y);
}

static void check_draw(bool degenerate);
static void slip_more_cb(lv_event_t *e)
{
    (void)e;
    if (s_nslip <= KISS_SLIP_PAGE) return;
    const int pages = kiss_slip_pages(s_nslip);
    slip_rows_scrub();
    slips_find((s_slip_page + 1) % pages);
    check_draw(false);
}

static void slip_over_cb(lv_event_t *e)
{
    (void)e;
    slip_rows_scrub();
    restore_screen();
}

static void check_screen(bool degenerate)
{
    if (degenerate) slips_forget(); else slips_find(0);
    check_draw(degenerate);
}

// Valid seed words the staging refused (store_and_finish): nothing is wrong
// with the paper, so this screen does not say so, and it never sends the
// owner to type words again. The words stay in s_w for TRY AGAIN, whatever
// made them (typed, camera, dice); BACK drops them for the chooser.
static void stage_retry_cb(lv_event_t *e) { (void)e; store_and_finish(); }
static void stage_back_cb(lv_event_t *e)
{
    kiss_wipe(s_w, sizeof s_w);
    s_nw = 0;
    goto_choose_cb(e);
}

static void stage_fail_screen(int rc)
{
    slips_forget();
    // BUSY: other seed words hold the staging (a seed card's, or words a
    // failed save may have written). Trying again cannot help.
    const bool busy = rc == WSEED_ERR_STAGE_BUSY;
    mk_screen(tr(STR_W_STAGE_FAIL_T), NULL);
    mk_body(tr(busy ? STR_W_STAGE_BUSY_B : STR_W_STAGE_FAIL_B), SX(48), SY(96),
            SX(704), WT_CONTENT_BOTTOM - SY(96), STOP_COL);
    if (!busy)
        wt_arrow_action(s_scr, tr(STR_C_TRY_AGAIN), false, true, WT_ACT_X,
                        WT_ACTION_Y, SX(260), false, stage_retry_cb, NULL);
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_BACK_X,
                    WT_ACTION_Y, SX(140), true, stage_back_cb, NULL);
}

static void check_draw(bool degenerate)
{
    const int nslip = degenerate ? 0 : s_nslip;
    mk_screen(tr(STR_W_CHECK_T),
              tr(degenerate ? cards_sub_key() : STR_W_CHECK_S));
    if (nslip > 0) {
        // The repairs, each with the code its seed words give: the code
        // under the seed words on the paper says which one is right. With
        // no code there, one repair is the usual case (60% on 12 words),
        // and the fingerprint screen after it shows the code again.
        int y = SY(140);
        lv_obj_t *b = mk_body(tr(STR_W_SLIP_B), SX(48), y, SX(704), SY(70),
                              INK_COL);
        lv_obj_update_layout(b);
        y += lv_obj_get_height(b) + SY(18);
        for (int k = 0; k < slips_on_page(); k++) {
            const char *w = kiss_lastword_word(s_slips[k].word);
            const int p = s_slips[k].pos;
            if (!w || p >= s_nw) continue;
            char m[WSEED_MAX_MNEMONIC], code[12] = "", row[64];
            uint8_t fp[4] = {0};
            {
                char keep[12];
                snprintf(keep, sizeof keep, "%s", s_w[p]);
                snprintf(s_w[p], sizeof s_w[p], "%s", w);
                join_words(m, sizeof m);
                snprintf(s_w[p], sizeof s_w[p], "%s", keep);
                kiss_wipe(keep, sizeof keep);
            }
            const bool have = kiss_seed_words_fp(m, fp) == 0;
            if (have)
                snprintf(code, sizeof code, "%02X%02X%02X%02X",
                         fp[0], fp[1], fp[2], fp[3]);
            kiss_wipe(m, sizeof m);
            kiss_wipe(fp, sizeof fp);
            if (!have) continue;          // no code, no row to take
            snprintf(row, sizeof row, tr(STR_W_SLIP_FMT), p + 1, w, code);
            lv_obj_t *q = wt_word_action(s_scr, LV_SYMBOL_EDIT, row, true,
                                         WT_INK, false, slip_pick_cb,
                                         (void *)(intptr_t)k);
            lv_obj_set_pos(q, SX(48), y);
            lv_obj_update_layout(q);
            y += lv_obj_get_height(q) + SY(6);
            kiss_wipe(row, sizeof row);
        }
        find_row(y + SY(12));
        wt_arrow_action(s_scr, tr(STR_W_START_OVER), true, false, SX(48),
                        WT_ACTION_Y, SX(240), false, slip_over_cb, NULL);
        if (nslip > KISS_SLIP_PAGE)
            wt_arrow_action(s_scr, tr(STR_H_MORE), false, false, SX(330),
                            WT_ACTION_Y, SX(250), false, slip_more_cb, NULL);
        return;
    }
    int by = SY(140);
    if (degenerate) {
        lv_obj_t *card = wt_card(s_scr, SX(48), SY(104), SX(704), SY(92));
        cards_bars_make(card, STOP_COL);
        // Scaled on the 3.5in, where the unscaled 224 left 94 px of empty glass
        // between the evidence and the sentence about it.
        by = KISS_NARROW ? SY(224) : 224;
    }
    lv_obj_t *body = mk_body(tr(degenerate ? STR_W_CARDS_BLOCK_B : STR_W_CHECK_B),
                             SX(48), by, SX(704), WT_CONTENT_BOTTOM - by, STOP_COL);
    if (!degenerate) {
        lv_obj_update_layout(body);
        find_row(by + lv_obj_get_height(body) + SY(18));
    }
    wt_arrow_action(s_scr, tr(STR_W_START_OVER), true, false, SX(48),
                    WT_ACTION_Y, SX(240), false, goto_restore_cb, NULL);
}

// Kept apart from the block screen for the title and the colour, not for the
// way out: a draw that climbed the list is a different mistake from a draw of
// one word eleven times, and the owner should be told which they made.
static void cards_warn_screen(void)
{
    cards_verdict_screen(STR_W_CARDS_WARN_T, WARN_COL);
}

static void cards_block_screen(void)
{
    cards_verdict_screen(STR_W_CARDS_BLOCK_T, STOP_COL);
}

// The checksum explainer: why the last word is picked from a list. Two
// equations: a word IS a number, and the numbers have to land right. Symbols
// first, so the blocks below are confirming something already shown.
static void cards_cksum_screen(void)
{
    mk_screen(tr(STR_W_CKSUM_T), tr(STR_W_CKSUM_S));

    lv_obj_t *card = wt_card(s_scr, SX(48), SY(104), SX(704), SY(100));
    lv_obj_t *col = lv_obj_create(card);
    lv_obj_remove_style_all(col);
    lv_obj_set_pos(col, 0, 0);
    lv_obj_set_size(col, SX(704), SY(100));
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(col, SY(8), 0);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);

    // Both blocks below say "the numbers behind your words", and the diagram is
    // where one gets shown. It moved out to cksum_diagram when the words screen
    // grew a "?" carrying the same lesson: the equation is the lesson, so the
    // two places that teach it draw from one builder or they drift.
    cksum_diagram(col);

    // The verdict, kept where the flow can still see it. This screen is reached
    // clean or through USE ANYWAY, and a warning that vanishes on the next tap
    // is a warning the product forgot on the owner's behalf. Same place and
    // shape as the dice keypad's chip: TOP_RIGHT of the card, clear of the two
    // rows, which are numerals and glyphs and so the same width in every
    // locale. It cannot go in the row at y=210 -- the card bottoms at 204 and
    // the why blocks start at the mandated 232, leaving 28px for a 30px chip.
    //
    // No verdict chip, and that is the point. Every one of the five rules
    // refuses above this screen now, so reaching it means no rule FIRED -- and
    // a green tick turns that into "your draw is good", which is a claim the
    // judge is documented as unable to make. kiss_cards_q.h lists exactly what
    // walks through clean: a memorised phrase, a song lyric, a set chosen word
    // by word while feeling random, a loose cluster typed out of order. The
    // module promises one direction only, that a set it BLOCKS carries no
    // secret, and the tick was quietly promising the converse at the most
    // reassuring possible moment.
    //
    // So the screen states facts and makes no judgement: what the checksum is,
    // what it catches, and how many of the 2048 fit. The verdict the device CAN
    // honestly give is the checksum one, and it is on WRITE THESE DOWN where it
    // belongs ("these add up" -- about the arithmetic, not about the draw).

    // The one concrete number: how many of the 2048 list words fit these.
    char fit[96];
    snprintf(fit, sizeof fit, tr(STR_W_CKSUM_FIT_FMT), s_ncand);
    lv_obj_t *fl = mk_lbl(fit, SX(48), SY(210), wt_font23(), wt_accent());
    lv_obj_set_width(fl, SX(704));
    lv_obj_set_style_text_align(fl, LV_TEXT_ALIGN_CENTER, 0);

    // What the last word is and what it catches, as rows under the count.
    // They were two columns of grey; the count line is why these start at 252
    // rather than the 220 the blind draw's do.
    {
        wt_fact_t facts[2] = {
            { .cap = tr(STR_W_CKSUM_W1_H), .val = tr(STR_W_CKSUM_W1_B),
              .icon = WT_ICON_KEY },
            { .cap = tr(STR_W_CKSUM_W2_H), .val = tr(STR_W_CKSUM_W2_B),
              .icon = LV_SYMBOL_WARNING,
              .icon_col = WT_WARN },
        };
        wt_facts(s_scr, SY(252), facts, 2);
    }

    // 48, not the corner: cards_cancel_cb discards the typed words on one tap.
    wt_arrow_action(s_scr, tr(STR_C_CANCEL), true, false, SX(48), WT_ACTION_Y,
                    SX(140), false, cards_cancel_cb, NULL);
    wt_arrow_action(s_scr, tr(STR_W_CKSUM_GO), false, true, SX(452), WT_ACTION_Y,
                    SX(300), true, cards_pick_go_cb, NULL);
}

static void cards_cksum_open(void)
{
    char partial[WSEED_MAX_MNEMONIC];
    join_words(partial, sizeof partial);
    s_ncand = kiss_lastword_candidates(partial, s_cand);
    kiss_wipe(partial, sizeof partial);
    s_cpage = 0;
    if (s_ncand <= 0) {
        // Unreachable by construction: every typed word came off the
        // suggestions, so the prefix is wordlist words and the count is 128 or 8.
        // Still never a dead branch on a seed path.
        check_screen(false);
        return;
    }

    // Judge the owner's own words HERE, before the checksum word joins them and
    // makes every set look finished. This is the cards analogue of judging the
    // raw dice digits before SHA256 whitens them.
    //
    // This function is the cards path's alone -- restore_accept_cb reaches it
    // under if (s_cards) and nothing else calls it -- which is why the check
    // lives here and not on the keyboard the restore, verify and amnesic load
    // flows all share. A pre-existing wallet whose words happen to repeat one
    // must still restore, and by construction it cannot reach this line.
    {
        unsigned n = 0;
        for (int i = 0; i < s_nw && n < 24; i++) {
            int k = kiss_lastword_index(s_w[i]);
            if (k < 0) { n = 0; break; }   // unreachable: every word came off the grid
            s_cidx[n++] = (uint16_t)k;
        }
        kiss_cards_judge(s_cidx, n, &s_cq);
    }
    // kiss_cards_blocked covers all five now, so the split below is only about
    // which screen says it: the two that prove the set carries nothing get the
    // stop colour and their own title, the three statistical ones stay amber.
    if (kiss_cards_blocked(&s_cq)) {
        if (s_cq.flags & WC_F_DEGEN) cards_block_screen();
        else                         cards_warn_screen();
        return;
    }
    cards_cksum_screen();
}

// ---- cards: pick the last word ----
// 4 x 4 word pages: the 24 word draw fits its 8 candidates on one page, the
// 12 word draw pages its 128 in 8. Every candidate is a real English BIP39
// word, untranslated on purpose, exactly as the reveal grid shows them.
#define CARDS_PER_PAGE 16

static void cards_page_cb(lv_event_t *e)
{
    s_cpage += (int)(intptr_t)lv_event_get_user_data(e);
    cards_pick_screen();
}

static void cards_pick_cb(lv_event_t *e)
{
    int pos = (int)(intptr_t)lv_event_get_user_data(e);
    const char *w = kiss_lastword_word(s_cand[pos]);
    if (!w) return;
    snprintf(s_w[s_count - 1], sizeof s_w[0], "%s", w);
    // The set is checksum valid by construction, so store_and_finish cannot
    // refuse it; the reveal and quiz see a full seed like any other mode.
    s_nw = s_count;
    s_wpage = 0;
    words_screen();
}

static void cards_pick_screen(void)
{
    const int pages = (s_ncand + CARDS_PER_PAGE - 1) / CARDS_PER_PAGE;
    if (s_cpage < 0) s_cpage = 0;
    if (s_cpage >= pages) s_cpage = pages - 1;

    mk_screen(tr(STR_W_CARDS_PICK_T), tr(STR_W_CARDS_PICK_S));

    const int first = s_cpage * CARDS_PER_PAGE;
    int on = s_ncand - first;
    if (on > CARDS_PER_PAGE) on = CARDS_PER_PAGE;
    const int rows = (on + 3) / 4;

    // The grid keeps the chooser frame; the candidates inside it are bare
    // words now, each with the 8px ext click area the word action carries,
    // on the same 176x66 pitch the boxes used.
#if KISS_NARROW
    // 66 with a 42 pitch on the 3.5in: the scaled 69 and 44 ran four rows to
    // 259, so the frame had no bottom edge and the last row's words sat on the
    // band. Four rows end at 240; the 26 px words keep their 8 px click margin
    // without two targets overlapping.
    const int grid_y = 66, grid_top = 10, grid_pitch = 42;
    lv_obj_t *card = wt_card(s_scr, WT_CHOICE_X, grid_y, WT_CHOICE_W,
                             rows * grid_pitch + 6);
#else
    const int grid_top = SY(24), grid_pitch = SY(66);
    lv_obj_t *card = wt_card(s_scr, WT_CHOICE_X, SY(104), WT_CHOICE_W, rows * SY(66) + SY(22));
#endif
    for (int k = 0; k < on; k++) {
        lv_obj_t *w = wt_word_action(card, NULL,
                                     kiss_lastword_word(s_cand[first + k]),
                                     true, WT_INK, false, cards_pick_cb,
                                     (void *)(intptr_t)(first + k));
        lv_obj_set_pos(w, SX(14) + (k % 4) * SX(176), grid_top + (k / 4) * grid_pitch);
    }

    // Same action row contract as the reveal pager: CANCEL only on page one,
    // BACK owns that slot on later pages, NEXT while there is more to see.
    if (s_cpage == 0)
        wt_arrow_action(s_scr, tr(STR_C_CANCEL), true, false, SX(48), WT_ACTION_Y,
                        SX(160), false, cards_cancel_cb, NULL);
    else
        wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(48), WT_ACTION_Y,
                        SX(160), false, cards_page_cb, (void *)(intptr_t)-1);
    if (s_cpage < pages - 1)
        wt_arrow_action(s_scr, tr(STR_R_NEXT), false, true, SX(430), WT_ACTION_Y,
                        SX(322), true, cards_page_cb, (void *)(intptr_t)1);
    if (pages > 1) {
        char cnt[40];
        snprintf(cnt, sizeof cnt, "%d-%d / %d", first + 1, first + on, s_ncand);
#if KISS_NARROW
        // Centred on the row's own line: the scaled 277 sat the counter 5 px
        // above the baselines of the actions either side of it.
        mk_lbl(cnt, SX(232),
               WT_ACTION_Y + (WT_ACTION_H - lv_font_get_line_height(wt_font23())) / 2,
               wt_font23(), MUT_COL);
#else
        mk_lbl(cnt, SX(232), SY(416), wt_font23(), MUT_COL);
#endif
    }
}

// ---- word count ----
static void count_pick_cb(lv_event_t *e)
{
    s_count = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_cards) { cards_intro_screen(); return; }
    // Dice no longer reaches this screen (method_dice_cb goes straight to the
    // keypad at 12). The branch stays because dice_need() still reads s_count
    // for the floor under the tally: if a future change puts the choice back,
    // this is the line that has to work, and a dead branch is cheaper than
    // rediscovering why the floor was 50.
    if (s_dice)  { dice_screen(); return; }
    if (s_restore) restore_screen();
    else entropy_screen();
}

static void goto_method_cb(lv_event_t *e) { (void)e; method_screen(); }

static void count_screen(void)
{
    // Reached while RESTORING, where the count is not a choice at all -- it is
    // a fact about the paper already in the owner's hand, and getting it wrong
    // is the difference between finding your wallet and not.
    //
    // No creation path arrives here any more. Camera, dice and BLIND DRAW all
    // make 12 and go straight to their own screens. This page used to ask a
    // newcomer to pick between two numbers neither of which they could
    // evaluate, immediately before making the only key they will ever have,
    // and the honest answer to the question was that it does not matter:
    // 128 bits is not brute forceable by anything.
    //
    // s_restore is therefore always true here. The ternary stays because the
    // screen still reads better with the branch visible than with a comment
    // explaining why a title is unconditional.
    mk_screen(s_restore ? tr(STR_W_RESTORE_T) : tr(STR_W_NEW_T), tr(STR_W_HOWMANY));
    // Rows, on the chooser grid the storage and create-or-restore screens use.
    // LIST for a count of words. No tick on either: the paper decides how many
    // words there are, so the device has no current answer to mark.
    //
    // Only typing reaches this screen. A QR or a card carries its own length,
    // and both are offered one screen earlier (how_screen), so this page asks
    // one question and every answer on it is a number.
    const char *const CSUB[2] = { tr(STR_W_12_NOTE), tr(STR_W_24_NOTE) };
    const lv_font_t *csf = wt_row_sub_font(CSUB, 2, WT_CHOICE_W, SETUP_CHOICE_H,
                                           true, true);
    wt_row_x(s_scr, LV_SYMBOL_LIST, tr(STR_W_12), tr(STR_W_12_NOTE), csf,
             NULL, NULL, WT_INK, false, WT_CHOICE_X, SETUP_CHOICE_Y(0),
             WT_CHOICE_W, SETUP_CHOICE_H, count_pick_cb, (void *)(intptr_t)12);
    wt_row_x(s_scr, LV_SYMBOL_LIST, tr(STR_W_24), tr(STR_W_24_NOTE), csf,
             NULL, NULL, WT_INK, false, WT_CHOICE_X, SETUP_CHOICE_Y(1),
             WT_CHOICE_W, SETUP_CHOICE_H, count_pick_cb, (void *)(intptr_t)24);
    if (!s_restore) {
        // UNREACHABLE, and left standing on purpose for one release.
        //
        // This was the seed explainer's second door: creating, row 2 was free,
        // and 306..382 is the slot the first setup screen puts the same card
        // in. It is dead now because no creation path reaches this screen --
        // camera, dice and BLIND DRAW all make 12 and go straight on.
        //
        // The door itself was right, and the argument for it still holds:
        // someone RESTORING owns a seed already, someone CREATING does not. If
        // a length choice ever comes back to a creation path, this is the block
        // that belongs with it. check_screen_coverage.py will name it as built
        // and never captured, which is the correct report -- it is built by a
        // branch nothing takes.
        lv_obj_t *hc = wt_card(s_scr, WT_CHOICE_X, SY(306), WT_CHOICE_W, SY(76));
        wt_note(hc, tr(STR_W_SEED_HELP), SX(16), SY(22), WT_CHOICE_W - SX(32) - SX(34), SY(34));
        wt_help_chip(hc, WT_CHOICE_W - SX(44) - WT_HELP_CHIP_GROW, SY(23), MUT_COL,
                     whatseed_count_cb, NULL);   // less the grow: see the dice card's
        lv_obj_add_flag(hc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(hc, whatseed_count_cb, LV_EVENT_CLICKED, NULL);
    }
    // BACK to the screen that sent the owner here: the restore chooser, or
    // the amnesic load screen, which offers the same three ways in.
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_BACK_X,
                    WT_ACTION_Y, SX(140), true, goto_how_cb, NULL);
}

// ---- restore: what the seed words are on ----
// One question per screen. The count screen used to offer SCAN MY BACKUP as a
// third answer to "how many seed words?", and a tester holding a SeedQR read
// "backup" as somebody else's encrypted file and stopped there. This asks
// first what the owner is holding -- paper, a QR, a card -- and only typing
// goes on to the count. The amnesic load screen draws the same three rows,
// so both doors teach one shape.
static void how_type_cb(lv_event_t *e) { (void)e; count_screen(); }

// locked_first: the screen someone meets EVERY session (amnesic) leads with
// the encrypted backup, the only way in that leaves nothing readable lying
// around. The one time restore keeps typing first.
static void how_rows(lv_event_cb_t type_cb, lv_event_cb_t scan_cb,
                     lv_event_cb_t sd_cb, bool locked_first)
{
    static const char *const ICON[3] = {
        LV_SYMBOL_KEYBOARD, WT_ICON_QR, WT_ICON_SD
    };
    const int LBL[3] = { STR_W_TYPE_MY_WORDS, STR_W_SCAN_KEF_QR, STR_S_FROM_SD };
    const lv_event_cb_t CB[3] = { type_cb, scan_cb, sd_cb };
    const char *const SUB[3] = { tr(STR_W_LOAD_TYPE_NOTE),
                                 tr(STR_W_LOAD_SCAN_NOTE),
                                 tr(STR_W_LOAD_SD_NOTE) };
    const lv_font_t *f = wt_row_sub_font(SUB, 3, WT_CHOICE_W, SETUP_CHOICE_H,
                                         true, true);
    static const int8_t TYPE_FIRST[3] = { 0, 1, 2 }, LOCKED_FIRST[3] = { 1, 2, 0 };
    const int8_t *ord = locked_first ? LOCKED_FIRST : TYPE_FIRST;
    for (int i = 0; i < 3; i++) {
        const int k = ord[i];
        wt_row_x(s_scr, ICON[k], tr(LBL[k]), SUB[k], f, NULL, NULL, WT_INK,
                 false, WT_CHOICE_X, SETUP_CHOICE_Y(i), WT_CHOICE_W,
                 SETUP_CHOICE_H, CB[k], NULL);
    }
}

static void how_screen(void)
{
    mk_screen(tr(STR_W_RESTORE_T), tr(STR_W_RESTORE_HOW_S));
    how_rows(how_type_cb, restore_scan_cb, kef_sd_open_restore_cb, false);
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_BACK_X,
                    WT_ACTION_Y, SX(140), true, goto_choose_cb, NULL);
}

// ---- storage mode: the one question that decides what this device holds ----
// STAGE the answer, never apply it. This screen is step one of the wizard, so
// "AMNESIC" here used to erase the wallet the user already had before a
// single new word existed -- and BACK, or a power cut, then left them with
// neither. kiss_seed_commit applies it once the whole ritual is done.
static void storage_pick_cb(lv_event_t *e)
{
    kiss_seed_stage_mode((int)(intptr_t)lv_event_get_user_data(e));
    if (s_restore) {
        how_screen();            // restoring: paper, a QR or a card
        return;
    }
    // CREATING: 12 is the DEFAULT, and it is the right one. 128 bits is not
    // brute-forceable by anything, so the extra 128 buys margin against nothing
    // that can happen, while 24 words doubles the length of the ONE step where
    // a real mistake is likely -- copying them onto paper by hand and reading
    // them back. Camera keeps it outright; cards and dice offer the choice and
    // list 12 first, because on those two paths the owner is the one paying for
    // the extra length and can see what it costs. RESTORE takes whatever length
    // arrives, since seeds made on other signers are not ours to argue with.
    s_count = 12;
    method_screen();
}

static void storage_screen(void)
{
    mk_screen(tr(STR_W_STORE_T), tr(STR_W_STORE_S));

    // Three explicit storage names, always in the same order used by
    // Settings. The note is inside its control instead of hidden behind a
    // help card: this choice decides what an attacker or a border search can
    // recover after power-off.
    // DECIDED: the first boot storage chooser matches the Settings one row for row on
    // purpose, so neither may be reordered alone.
    // Geometry and OBJECT from WT_CHOICE_* and wt_row_x, matching
    // storage_chooser_screen() in kiss_settings.c row for row. The two screens
    // present the identical choice and must not drift apart again, which is why
    // the numbers live in kiss_theme.h and not in either file -- and now the
    // shape does too, which is the drift that actually happened last time.
    //
    // Nothing is selected here. In Settings one of the three IS the current
    // mode and wears the tick; this is first boot, there is no current mode yet,
    // and a tick on FLASH would be the device answering its own question.
    static const int MODE[3] = {
        WSEED_MODE_KEEP, WSEED_MODE_SD, WSEED_MODE_AMNESIC
    };
    static const char *const ICON[3] = {
        LV_SYMBOL_SAVE, WT_ICON_SD, WT_ICON_SECRET
    };
    const int BTN[3] = { STR_W_KEEP_BTN, STR_W_SD_BTN, STR_W_AMNESIC_BTN };
    // The FLASH note tells the truth about what a chip dump would find, which
    // is the encryption state. Per HANDOFF-04's storage residual: when the
    // chip reports encryption OFF, this note is a caution not a footnote, so
    // it renders in WT_WARN not the default WT_MUT.
    bool enc = kiss_seed_flash_encrypted();
    const int NOTE[3] = {
        enc ? STR_W_FLASH_ENC_NOTE : STR_W_KEEP_NOTE,
        STR_W_SD_NOTE, STR_W_AMNESIC_NOTE
    };
    const char *const SSUB[3] = { tr(NOTE[0]), tr(NOTE[1]), tr(NOTE[2]) };
    const lv_font_t *ssf = wt_row_sub_font(SSUB, 3, WT_CHOICE_W, SETUP_CHOICE_H,
                                           true, true);
    for (int i = 0; i < 3; i++) {
        lv_obj_t *row = wt_row_x(s_scr, ICON[i], tr(BTN[i]), tr(NOTE[i]), ssf,
                                 NULL, NULL, WT_INK, false,
                                 WT_CHOICE_X, SETUP_CHOICE_Y(i), WT_CHOICE_W,
                                 SETUP_CHOICE_H, storage_pick_cb,
                                 (void *)(intptr_t)MODE[i]);
        if (i == 0 && !enc) wt_row_sub_color(row, WT_WARN);
    }
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_BACK_X,
                    WT_ACTION_Y, SX(140), true, goto_choose_cb, NULL);
}

// ---- entry ----
bool kiss_setup_restoring(void) { return s_restore; }

static void new_cb(lv_event_t *e)     { (void)e; s_restore = false; storage_screen(); }
static void restore_cb(lv_event_t *e) { (void)e; s_restore = true;  storage_screen(); }
static void cancel_cb(lv_event_t *e)
{
    (void)e;
    // The storage answer is staged before the mnemonic exists. Cancelling the
    // wizard must drop that answer as well as any staged words, otherwise the
    // next setup/login can inherit a mode the owner never committed.
    kiss_seed_discard();
    // Captured entropy is seed material too: a cancel from the tap screen must
    // not leave the camera's two chains sitting in RAM for the next flow.
    memset(s_cam_chain, 0, sizeof s_cam_chain);
    memset(s_cam_trng, 0, sizeof s_cam_trng);
    s_cam_have = false;
    kiss_tapent_reset();
    close_all();
}

static void setup_lang_picked(void)
{
    choose_screen();                   // mk_screen replaces s_scr (overlay dies with it)
}

static void setup_lang_cb(lv_event_t *e)
{
    (void)e;
    kiss_lang_picker_open(s_scr, setup_lang_picked);
}

// Both buttons on the choice screen talk about the SEED, and nothing on the
// device said what one is. This screen does: the ordered words are a BIP39
// mnemonic, they plus the passphrase are the wallet, and any compatible BIP39
// signer can rebuild it from them. It is reachable before either choice is
// made, because that is when the question is actually being asked.
// It is a full SCREEN, not an overlay, so BACK has to be told where it came
// from (s_whatseed_ret). It used to go to choose_screen unconditionally, which
// was right while the first screen was the only door -- and would have thrown
// away a storage mode and a method the moment a second one opened.
static void whatseed_back_cb(lv_event_t *e)
{
    (void)e;
    void (*ret)(void) = s_whatseed_ret;
    s_whatseed_ret = NULL;
    if (ret) ret(); else choose_screen();
}

static void whatseed_open(void (*ret)(void))
{
    s_whatseed_ret = ret;
    // No subtitle: the trail owns that row now. This was a title, a subtitle,
    // a 704x64 card holding wt_diagram_fp and a three paragraph body -- the
    // last screen on the device still built from the shape the redesign
    // replaced, on the one page a newcomer opens to find out what any of this
    // is.
    mk_screen(tr(STR_W_WHATSEED_T), NULL);
    {
        char trail[96];
        snprintf(trail, sizeof trail, "%s / %s", tr(STR_G_TRAIL_SETUP),
                 tr(STR_H_TRAIL_TERMS));
        wt_trail(s_scr, WT_ICON_WHAT, trail, false);
    }

    // The diagram is CUT, not restyled. It drew "words + passphrase -> keys",
    // which is what the headline now says in words, and a picture that
    // repeats the headline is decoration. The test that separates it from the
    // airgap diagram, which stays: if the headline already says it, the
    // picture is not carrying anything.
    //
    // The fact block is what satisfies rule 1 instead, and it says more than
    // the equation did -- the equation could not say WRITE BOTH DOWN or that
    // the words alone open the decoy.
    wt_fact_t facts[3] = {
        { .cap = tr(STR_W_WHATSEED_F1_C), .val = tr(STR_W_WHATSEED_F1_V),
          .icon = LV_SYMBOL_EDIT },
        { .cap = tr(STR_W_WHATSEED_F2_C), .val = tr(STR_W_WHATSEED_F2_V),
          .icon = WT_ICON_SECRET },
        { .cap = tr(STR_G_TECHNICAL), .val = tr(STR_T_SEED_TERM),
          .icon = LV_SYMBOL_LIST },
    };
    wt_explain(s_scr, tr(STR_W_WHATSEED_HEAD), tr(STR_W_WHATSEED_B), facts, 3);

    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_BACK_X,
                    WT_ACTION_Y, SX(140), true, whatseed_back_cb, NULL);
}

static void whatseed_cb(lv_event_t *e) { (void)e; whatseed_open(choose_screen); }

// The second door, and the better one for anyone who got past the first
// without reading it: W_WHATSEED_S is literally "12 or 24 ordered words,
// called a BIP39 mnemonic", which is the count screen's whole question. The
// first screen asks whether you have a seed; this one is where a newcomer is
// first asked to DECIDE something about it.
static void whatseed_count_cb(lv_event_t *e) { (void)e; whatseed_open(count_screen); }

static void choose_screen(void)
{
    mk_screen(tr(STR_W_SETUP_T), tr(STR_W_SETUP_S));
    // The language control sits on the title's row, so the title gets 496.
    // French, Italian and Portuguese titles reached into it at font34.
    wt_title_fit(s_scr, SX(496));
    // A whole sentence on each row, not the bare word "seed": nobody arrives
    // knowing what a seed is, and this is the first screen a new owner ever
    // reaches. STR_W_CREATE_NEW and STR_W_RESTORE_FROM_WORDS keep their short
    // labels for the Settings-side actions that also reuse them; they never
    // lead a new owner in cold, so the shorthand still reads.
    // A ROW per choice. This is the first screen a new owner ever sees, and it
    // was two buttons with two paragraphs floating beside them; which paragraph
    // belonged to which button was left to the reader's eye. A row settles that
    // by construction, and it is the shape the rest of the device now uses for
    // every list of options.
    //
    // The primary fill is gone with the pills. "New wallet first" is said by
    // being the first row, which is how every list on this device says what to
    // reach for first, and it is said better: a filled button beside a hollow
    // one on the very first screen looks like one choice is disabled.
    //
    // PLUS for making one, LOOP for bringing one back. Both are in the baked
    // SYMS set, and this is the one screen where a reader may not have the
    // language yet -- the picker sits in the corner beside them.
    const char *const NSUB[2] = { tr(STR_W_NEW_NOTE), tr(STR_W_RESTORE_NOTE) };
    const lv_font_t *nsf = wt_row_sub_font(NSUB, 2, WT_CHOICE_W, WT_CHOICE_H,
                                           true, true);
    wt_row_x(s_scr, LV_SYMBOL_PLUS, tr(STR_W_CHOOSE_NEW), tr(STR_W_NEW_NOTE),
             nsf, NULL, NULL, WT_INK, false, WT_CHOICE_X, WT_CHOICE_Y(0),
             WT_CHOICE_W, WT_CHOICE_H, new_cb, NULL);
    wt_row_x(s_scr, LV_SYMBOL_LOOP, tr(STR_W_CHOOSE_RESTORE),
             tr(STR_W_RESTORE_NOTE), nsf, NULL, NULL, WT_INK, false,
             WT_CHOICE_X, WT_CHOICE_Y(1), WT_CHOICE_W, WT_CHOICE_H,
             restore_cb, NULL);
    // "WHAT IS A SEED?" was a third pill, then a bare "?" chip parked at
    // (752, 66) in the header lane. Both were wrong in opposite directions. The
    // pill ranked a question equal to the two decisions; the naked chip ranked
    // it as nothing at all, floating in the gutter beside a subtitle it did not
    // belong to, so the first screen a new owner ever sees offered a control
    // with no clue what it opened.
    //
    // A short note card in the same 716 lane, with the "?" in ITS top right
    // corner, is what the rest of the device already does (kiss_scan.c, and
    // the export note in kiss_info.c). Now the mark is attached to the words
    // that say what it answers. It is not a third choice: it is 76 tall where
    // the rows are 96, carries no icon badge and no chevron, and sits below the
    // pair rather than in their rhythm.
    //
    // 306..382, under the second row (which ends at 294) and clear of
    // WT_CONTENT_BOTTOM at 398.
    {
        // One line's worth of height for the note, vertically centred with the
        // chip. wt_note_fit takes the biggest font that fits the box it is
        // given, so a taller box does NOT mean bigger type here -- it means a
        // short sentence stranded at the top of a half empty card.
#if KISS_NARROW
        // 200..242 on the 3.5in: scaled, the card's bottom edge landed on the
        // band's own top line at 254 and read as cut off. 42 still centres one
        // line and the mark with 11 px above and below.
        lv_obj_t *hc = wt_card(s_scr, WT_CHOICE_X, WT_CHOICE_Y(1) + WT_CHOICE_H + 8,
                               WT_CHOICE_W, 42);
        // The note stops 4 px short of the ring, which is 8 px wider than the
        // lane the wide chip leaves it.
        wt_note(hc, tr(STR_W_SEED_HELP), SX(16), 12,
                WT_CHOICE_W - SX(32) - SX(34) - 2 * WT_HELP_CHIP_GROW, SY(34));
        wt_help_chip(hc, WT_CHOICE_W - SX(44) - WT_HELP_CHIP_GROW, 11, MUT_COL,
                     whatseed_cb, NULL);   // less the grow: see the dice card's
#else
        lv_obj_t *hc = wt_card(s_scr, WT_CHOICE_X, SY(306), WT_CHOICE_W, SY(76));
        wt_note(hc, tr(STR_W_SEED_HELP), SX(16), SY(22), WT_CHOICE_W - SX(32) - SX(34), SY(34));
        wt_help_chip(hc, WT_CHOICE_W - SX(44), SY(23), MUT_COL, whatseed_cb, NULL);
#endif
        // The whole card opens it, not just the 30px mark. Someone who does not
        // know what a seed is will reach for the sentence, not the punctuation.
        lv_obj_add_flag(hc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(hc, whatseed_cb, LV_EVENT_CLICKED, NULL);
    }
    // DECIDED: the FIRST screen of setup has no CANCEL on a signer with no
    // keys, because there is nothing to cancel to. This is the one place the
    // "no screen without an exit" rule is deliberately not applied, and the
    // rule's own case says why: it was written for the WORDS screen, where an
    // owner mid flow could only go forward or pull the power. Here the two
    // choices ARE the way on, and the language picker is in the corner.
    //
    // What CANCEL did instead was strand people. It closed the wizard onto the
    // fruit game, and the only route back into a keyless signer is the KISS
    // draw -- printed on a card in the packaging and nowhere on the glass. So
    // an owner who backed out of setup, or drew the gesture before knowing
    // what it opened, was holding a signing device that had become a game.
    //
    // The obvious fix is the one that must NOT be built: a way in on the cover
    // itself. kiss_seed_exists() is false on an AMNESIC signer with no session
    // loaded and on an SD signer with its card out, so a cover that offers
    // setup whenever there are no keys wears a signer's name permanently on
    // the two modes that need the cover most. That is the decoy, gone.
    //
    // With keys, CANCEL stays exactly as it was: the wizard is reached from
    // Settings then, there is a device behind it, and going back is correct.
    if (kiss_seed_exists())
        wt_arrow_action(s_scr, tr(STR_C_CANCEL), true, false, WT_BACK_X,
                        WT_ACTION_Y, SX(140), true, cancel_cb, NULL);
    // The third way in, and the one that stores nothing: the keys stay on a
    // Satochip card. Not a row, because it is not a way to make or bring
    // back seed words; the bar's action slot is free on this screen. Only on
    // a signer holding no seed words: with words stored, every backup and
    // storage screen would describe those words, not the card's keys.
    else
        wt_arrow_action(s_scr, tr(STR_W_CARD_BTN), false, false, WT_ACT_X,
                        WT_ACTION_Y, SX(320), false, card_open_cb, NULL);

    // first boot happens BEFORE Settings is reachable: a fresh device must not
    // trap its owner in English, so the language picker lives here too
    {
        int li = i18n_get_lang();
        const char *nat = i18n_lang_info(li)->native;
        const char *par = strstr(nat, " (");
        char sn[24];
        size_t n = par ? (size_t)(par - nat) : strlen(nat);
        if (n >= sizeof sn) n = sizeof sn - 1;
        memcpy(sn, nat, n);
        sn[n] = 0;
        lv_obj_t *lp = wt_word_action(s_scr, NULL, sn, true, WT_INK, false,
                                      setup_lang_cb, NULL);
        if (img_lang_flags[li]) {
            // The flag leads the name: created after the label, moved to
            // index 0 so the flex row lays it first.
            lv_obj_t *fl = lv_image_create(lp);
            lv_image_set_src(fl, img_lang_flags[li]);
            lv_obj_remove_flag(fl, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_move_to_index(fl, 0);
        }
        lv_obj_update_layout(lp);
        // On the title's own line on the 3.5in, for the reason the dice
        // screen's DICE / COIN pair is: at the scaled 21 it floated between
        // the title and the subtitle.
        lv_obj_set_pos(lp, SX(752) - lv_obj_get_width(lp), KISS_NARROW ? 7 : SY(32));
    }
}

// ---- AMNESIC per-session load: type the words, or scan them ----
// The scan takes a seed QR made on Krux or SeedSigner (SeedQR, CompactSeedQR
// or the plain words) and the encrypted backup this device writes
// (kiss_kef.h). This device never writes an unencrypted seed QR. Everything
// here stages into RAM; nothing can reach flash because kiss_seed_commit is a
// no-op in this mode.
static void load_screen(void);
static void load_screen_fwd(void) { load_screen(); }

static void load_type_cb(lv_event_t *e)
{
    (void)e;
    s_restore = true;
    count_screen();                 // word count -> the usual restore keypad
}

static void load_new_cb(lv_event_t *e)
{
    (void)e;
    s_load = false;                 // a fresh wallet needs the whole ritual
    choose_screen();
}

static void load_back_cb(lv_event_t *e) { (void)e; load_screen(); }

// ---- KEF: an encrypted backup arriving where a seed was expected ----
// The chokepoint is qr_text_cb (and the file picker below): the payload still
// has its real length and no string assumption has been made. kef_sniff can
// never claim a seed QR's shape (kiss_kef.h), so a plain seed square never
// meets a password prompt. Version 20 within the work-factor cap gets the
// password keyboard; every other well-formed envelope is refused BEFORE a
// password is asked for — nothing the owner could type changes that answer.
static uint8_t s_kef_env[KEF_MAX_ENV];
static size_t  s_kef_env_len;

static void kef_wipe_env(void)
{
    kiss_wipe(s_kef_env, sizeof s_kef_env);
    s_kef_env_len = 0;
}

static void kef_bad_screen(void)
{
    mk_screen(tr(STR_W_KEF_BAD_T), tr(STR_W_KEF_BAD_S));
    wt_body_para(s_scr, tr(STR_W_KEF_BAD_B), SY(140));
    wt_arrow_action(s_scr, tr(STR_C_TRY_AGAIN), false, true, SX(452),
                    WT_ACTION_Y, SX(300), true,
                    s_qr_from_restore ? goto_how_cb : load_back_cb, NULL);
}

static int kef_open_cb(const char *pass, size_t len)
{
    uint8_t plain[WSEED_MAX_MNEMONIC];
    char words[WSEED_MAX_MNEMONIC];
    size_t plen = 0;
    int rc = kiss_kef_open(pass, len, s_kef_env, s_kef_env_len,
                           plain, sizeof plain, &plen);
    // The plaintext convention is Krux's: BIP39 entropy bytes, or a text
    // mnemonic. One reader takes both.
    if (rc == 0)
        rc = kiss_seed_from_plaintext((const char *)plain, plen, words,
                                      sizeof words);
    if (rc == 0)
        rc = kiss_seed_stage(words);
    if (rc == 0) {
        kiss_seed_set_entropy_note(WSEED_ENTQ_NONE);   // as qr_text_cb, and why
        kiss_seed_set_source(WSEED_SRC_KEF);
    }
    kiss_wipe(words, sizeof words);
    kiss_wipe(plain, sizeof plain);
    return rc == 0 ? 0 : -1;
}

static void kef_done_cb(void)
{
    kef_wipe_env();
    void (*cb)(void) = s_done;          // the same tail a scanned seed takes
    s_load = false;
    close_all();
    if (cb) cb();
}

static void kef_cancel_cb(void)
{
    kef_wipe_env();
    if (s_qr_from_restore) how_screen();
    else load_screen();
}

// 1 = the payload was KEF and has been routed (password prompt or refusal);
// 0 = not an envelope, the seed paths should have it.
// Scratch for the unarmoring step. File scope because both callers already
// sit on an LVGL event stack carrying a KEF_MAX_ENV buffer of their own.
static uint8_t s_kef_unarm[KEF_MAX_ENV];

static void qr_bad_screen(void);

static int kef_route(const uint8_t *data, size_t len)
{
    // One place for both doors: a Krux envelope wears base43 out of a QR and
    // base64 out of a file, and until this call the camera and the card both
    // refused it as "not an envelope". Raw stays the fast path -- kef_unarmor
    // returns -1 for it and the buffer below is untouched.
    size_t un_len = 0;
    if (kef_unarmor(data, len, s_kef_unarm, sizeof s_kef_unarm, &un_len) == 0) {
        data = s_kef_unarm;
        len  = un_len;
    }
    if (!kef_sniff(data, len)) return 0;
    // An encrypted PASSPHRASE this signer made (kiss_kef.h, KEF_PASS_TAG). It
    // is an envelope and it opens, and a passphrase of 16 or 32 characters is
    // the shape of seed entropy: with its password it would load as seed
    // words nobody chose, and the owner would receive to keys no backup
    // names. Refused by its name, before a password is asked for.
    if (kef_is_passphrase(data, len)) {
        kiss_wipe(s_kef_unarm, sizeof s_kef_unarm);
        qr_bad_screen();
        return 1;
    }
    kef_env_t e;
    if (len <= sizeof s_kef_env && kef_parse(data, len, &e) == 0
        && kef_can_open(e.version)
        && e.iter_eff <= KEF_MAX_EFF_ITER) {
        memcpy(s_kef_env, data, len);
        s_kef_env_len = len;
        kiss_ui_kef_pass_open(false, kef_open_cb, kef_done_cb, kef_cancel_cb);
    } else {
        kef_bad_screen();
    }
    return 1;
}

// ---- the .kef file picker (FROM SD CARD on both restore screens) ----
#define KEF_PICK_MAX 3
static char s_kef_files[KEF_PICK_MAX][SD_NAME_LEN];

static void kef_sd_pick_screen(void);
static void kef_sd_retry_cb(lv_event_t *e) { (void)e; kef_sd_pick_screen(); }

static void kef_pick_back_cb(lv_event_t *e)
{
    (void)e;
    if (s_qr_from_restore) how_screen();
    else load_screen();
}

static void kef_file_tap_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    uint8_t buf[KEF_MAX_ENV];
    size_t n = 0;
    int rc = platform_sd_mount() == 0
                 ? platform_sd_read(s_kef_files[idx], buf, sizeof buf, &n)
                 : -1;
    platform_sd_unmount();
    if (rc != 0 || n == 0 || !kef_route(buf, n))
        kef_bad_screen();       // unreadable, oversized, or not an envelope
    kiss_wipe(buf, sizeof buf);
}

static void kef_sd_pick_screen(void)
{
    if (platform_sd_mount() != 0) {
        platform_sd_unmount();
        mk_screen(tr(STR_W_SD_MISSING_T), NULL);
        wt_body_para(s_scr, tr(STR_W_KEF_SD_NONE_B), SY(140));
        wt_arrow_action(s_scr, tr(STR_C_TRY_AGAIN), false, true, SX(452),
                        WT_ACTION_Y, SX(300), true, kef_sd_retry_cb, NULL);
        wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(48), WT_ACTION_Y,
                        SX(140), false, kef_pick_back_cb, NULL);
        return;
    }
    int total = 0;
    int n = platform_sd_list_kef(s_kef_files, KEF_PICK_MAX, &total);
    platform_sd_unmount();
    if (n <= 0) {
        mk_screen(tr(STR_W_KEF_SD_T), NULL);
        wt_body_para(s_scr, tr(STR_W_KEF_SD_EMPTY), SY(140));
        wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_BACK_X,
                        WT_ACTION_Y, SX(140), true, kef_pick_back_cb, NULL);
        return;
    }
    mk_screen(tr(STR_W_KEF_SD_T), tr(STR_W_KEF_SD_S));
    for (int i = 0; i < n; i++)
        wt_row_x(s_scr, WT_ICON_LOCK, s_kef_files[i], NULL, NULL, NULL, NULL,
                 WT_INK, false, WT_CHOICE_X, SETUP_CHOICE_Y(i), WT_CHOICE_W,
                 SETUP_CHOICE_H, kef_file_tap_cb, (void *)(intptr_t)i);
    if (total > n) {
        // the same window note the cards pager draws: digits carry it all
        char cnt[32];
        snprintf(cnt, sizeof cnt, "%d / %d", n, total);
#if KISS_NARROW
        // Centred on the row's own line: the scaled 277 sat the counter 5 px
        // above the baselines of the actions either side of it.
        mk_lbl(cnt, SX(232),
               WT_ACTION_Y + (WT_ACTION_H - lv_font_get_line_height(wt_font23())) / 2,
               wt_font23(), MUT_COL);
#else
        mk_lbl(cnt, SX(232), SY(416), wt_font23(), MUT_COL);
#endif
    }
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_BACK_X,
                    WT_ACTION_Y, SX(140), true, kef_pick_back_cb, NULL);
}

static void kef_sd_open_restore_cb(lv_event_t *e)
{
    (void)e;
    s_qr_from_restore = true;           // refusals return to the restore chooser
    kef_sd_pick_screen();
}

static void kef_sd_open_load_cb(lv_event_t *e)
{
    (void)e;
    s_qr_from_restore = false;          // refusals return to the load screen
    kef_sd_pick_screen();
}

static void qr_bad_screen(void)
{
    mk_screen(tr(STR_W_QRBAD_T), tr(STR_W_QRBAD_S));
    wt_body_para(s_scr, tr(STR_W_QRBAD_B), SY(140));
    wt_arrow_action(s_scr, tr(STR_C_TRY_AGAIN), false, true, SX(452),
                    WT_ACTION_Y, SX(300), true,
                    s_qr_from_restore ? goto_how_cb : load_back_cb, NULL);
}

// The scan screen owns the camera; it hands us the first decoded payload. An
// encrypted backup goes to its password. Anything else lands on the screen
// above with nothing loaded, and that includes a plain seed QR (SeedQR,
// CompactSeedQR, the words as text): seed words in a square any camera can
// read are seed words left within reach, and whoever has them on paper can
// type them in once. Only the encrypted backup comes in by camera.
static void qr_text_cb(const char *txt, size_t len)
{
    if (kef_route((const uint8_t *)txt, len))
        return;                          // an encrypted backup
    qr_bad_screen();
}

static void qr_cancel_cb(void) { load_screen(); }

// Same scan, reached from the wizard's word-count screen instead. Cancel and a
// bad scan go back there rather than to the amnesic load screen.
// The restore chooser, or the amnesic load screen when that is the door the
// owner came in by: both offer the same three ways in.
static void goto_how_cb(lv_event_t *e)
{
    (void)e;
    if (s_load) load_screen();
    else how_screen();
}
static void restore_qr_cancel_cb(void)   { how_screen(); }

static void restore_scan_cb(lv_event_t *e)
{
    (void)e;
    s_qr_from_restore = true;
    kiss_scan_open_raw(s_parent, KISS_SCAN_TASK_BACKUP, qr_text_cb,
                       restore_qr_cancel_cb);
}

static void load_scan_cb(lv_event_t *e)
{
    (void)e;
    s_qr_from_restore = false;   // amnesic load: a bad scan goes back to ITS screen
    kiss_scan_open_raw(s_parent, KISS_SCAN_TASK_BACKUP, qr_text_cb, qr_cancel_cb);
}

static void load_screen(void)
{
    mk_screen(tr(STR_W_LOAD_T), tr(STR_W_LOAD_S));
    // The restore chooser's three rows, so the two doors read the same: type
    // the words, scan a QR, or open a file on the card.
    how_rows(load_type_cb, load_scan_cb, kef_sd_open_load_cb, true);
    wt_arrow_action(s_scr, tr(STR_W_CARD_BTN), false, false, WT_ACT_X,
                    WT_ACTION_Y, SX(320), false, card_open_cb, NULL);
    wt_arrow_action(s_scr, tr(STR_W_CREATE_NEW), false, false, SX(560),
                    WT_ACTION_Y, SX(190), true, load_new_cb, NULL);
}

// ---- a Satochip card: the keys stay on it ----
// One screen that follows the card worker (kiss_cardtask.h): find the reader,
// find the card, read it, the PIN, the genuine check and the keys, or say
// what went wrong. The worker does all the talking on CPU1; this only polls
// its state from a timer and redraws when the state changes. Nothing here is
// stored: once the card's keys are read, main.c opens a card session and the
// home, exactly as a finished login would.
static void (*s_card_done)(void);
static lv_timer_t *s_card_tmr;
static lv_obj_t *s_card_body;
static int s_card_shown = -1;        // the kiss_ct_state the screen was drawn for
static int s_card_shown_detail = -1;
static bool s_card_wrong;            // the last PIN was wrong: say so, do not reopen
static bool s_card_new_ok;           // the owner tapped USE THIS CARD and it was saved
static bool s_card_save_failed;      // ...and the save failed: say so, offer it again

// SeedKeeper: the seed words go from the card into RAM for one session, and
// main.c then asks for the passphrase the way an amnesic load does.
static void (*s_seedcard_done)(void);
static char s_sk_words[WSEED_MAX_MNEMONIC];
static int s_sk_page;                // which three entries the list shows
static bool s_sk_failed;             // the words came but could not be opened

void kiss_setup_set_card_landing(void (*cb)(void)) { s_card_done = cb; }
void kiss_setup_set_seedcard_landing(void (*cb)(void)) { s_seedcard_done = cb; }

static bool card_sk(void) { return kiss_cardtask_kind() == CT_SEEDKEEPER; }

static void card_stop(void)
{
    if (s_card_tmr) { lv_timer_delete(s_card_tmr); s_card_tmr = NULL; }
    s_card_body = NULL;
    s_card_shown = -1;
    kiss_wipe(s_sk_words, sizeof s_sk_words);
}

static void card_screen(void);
static void card_kind_screen(void);

static void card_back_cb(lv_event_t *e)
{
    (void)e;
    kiss_cardtask_cancel();
    card_stop();
    card_kind_screen();
}

static void card_kind_back_cb(lv_event_t *e)
{
    (void)e;
    if (s_load) load_screen_fwd(); else choose_screen();
}

static int card_pin_check(const char *pin, size_t len)
{
    if (len < 4 || len > 16)
        return -1;                   // not a PIN the card takes: nothing sent
    s_card_wrong = false;
    kiss_cardtask_pin(pin, len);
    return 0;
}
static void card_pin_done(void) {}   // the timer shows what the card says
static void card_pin_cancel(void) { card_back_cb(NULL); }

static void card_pin_open_cb(lv_event_t *e)
{
    (void)e;
    kiss_ui_card_pin_open(card_pin_check, card_pin_done, card_pin_cancel);
}

static void card_flags_reset(void)
{
    s_card_wrong = false;
    s_card_new_ok = false;
    s_card_save_failed = false;
    s_sk_failed = false;
    s_sk_page = 0;
    kiss_wipe(s_sk_words, sizeof s_sk_words);
}

static void card_retry_cb(lv_event_t *e)
{
    (void)e;
    card_flags_reset();
    kiss_cardtask_begin();
    card_screen();
}

static const char *card_fail_body(int code)
{
    switch (code) {
    case CT_E_NOT_CCID:     return tr(STR_CD_E_READER_B);
    case CT_E_NOT_SATOCHIP: return tr(card_sk() ? STR_CD_E_SK_APPLET_B : STR_CD_E_APPLET_B);
    case CT_E_BLANK:        return tr(card_sk() ? STR_CD_E_SK_BLANK_B : STR_CD_E_BLANK_B);
    case CT_E_BLOCKED:      return tr(STR_CD_E_BLOCKED_B);
    case CT_E_NOT_GENUINE:  return tr(STR_CD_E_FAKE_B);
    case CT_E_TWO_FA:       return tr(STR_CD_E_2FA_B);
    case CT_E_GONE:         return tr(STR_CD_E_GONE_B);
    case CT_E_OTHER_CARD:   return tr(STR_CD_E_OTHER_B);
    case CT_E_STORE_CARD:   return tr(STR_CD_E_STORE_B);
    default:                return tr(STR_CD_E_CARD_B);
    }
}

// The words for the state the worker is in; progress states share a screen.
static const char *card_text(kiss_ct_state st, int detail, char *buf, size_t n)
{
    if (s_sk_failed)
        return tr(STR_CD_SK_LOAD_E_B);
    switch (st) {
    case CT_FIND_CARD:   return tr(card_sk() ? STR_CD_SK_CARD_B : STR_CD_CARD_B);
    case CT_CONNECTING:  return tr(STR_CD_READING_B);
    case CT_NEED_PIN:
        if (s_card_wrong) {
            snprintf(buf, n, tr(STR_CD_PIN_BAD_FMT), detail);
            return buf;
        }
        return tr(STR_CD_READING_B);
    case CT_READY:
        // a card this signer has not remembered: it waits for USE THIS CARD
        if ((detail & CT_R_NEW) && !s_card_new_ok) {
            if (s_card_save_failed)
                return tr(STR_CD_E_SAVE_B);
            return tr(STR_CD_NEW_B);
        }
        if (card_sk())
            return tr(kiss_cardtask_seed_count() ? STR_CD_READING_B : STR_CD_SK_NONE_B);
        snprintf(buf, n, tr(STR_CD_CHECK_FMT), 13);
        return buf;
    case CT_UNLOCKING:
        if (card_sk())
            return tr(STR_CD_READING_B);
        snprintf(buf, n, tr(STR_CD_CHECK_FMT), detail);
        return buf;
    case CT_LOADING:     return tr(STR_CD_READING_B);
    case CT_LOADED:      return tr(STR_CD_SK_LOAD_E_B);
    case CT_FAILED:
        if (detail == CT_E_NOT_CCID) {
            // What it is instead, for whoever helps the owner from a photo.
            unsigned vid, pid, cls;
            char id[64];
            kiss_cardtask_usb_id(&vid, &pid, &cls);
            snprintf(id, sizeof id, tr(STR_CD_E_USB_ID_FMT), vid, pid, cls);
            snprintf(buf, n, "%s\n%s", card_fail_body(detail), id);
            return buf;
        }
        return card_fail_body(detail);
    case CT_REMOVED:     return tr(STR_CD_E_GONE_B);
    default:             return tr(STR_CD_READER_B);
    }
}

// Which actions a state offers: none while the card is being reached, ENTER
// PIN after a wrong one, TRY AGAIN after a refusal, USE THIS CARD on a card
// this signer has not remembered, FORGET OLD CARD when it is another card.
static int card_shape(kiss_ct_state st, int detail)
{
    if (s_sk_failed || st == CT_LOADED) return 2;
    if (st == CT_FAILED && detail == CT_E_OTHER_CARD) return 4;
    if (st == CT_FAILED || st == CT_REMOVED) return 2;
    if (st == CT_NEED_PIN && s_card_wrong)   return 1;
    if (st == CT_READY && (detail & CT_R_NEW) && !s_card_new_ok) return 3;
    return 0;
}

// The owner confirmed a new card: remember it, and the timer lands the
// session, so this screen is not deleted from inside its own button's event.
// A failed save keeps the screen, says so, and offers the button again.
static void card_use_cb(lv_event_t *e)
{
    (void)e;
    if (kiss_cardtask_remember() == 0) {
        s_card_new_ok = true;
        s_card_shown_detail = -1;        // a SeedKeeper redraws with its list
    } else {
        s_card_save_failed = true;
        s_card_shown_detail = -1;        // redraw with the failure
    }
}

// Forgetting is the one way another card gets in, so it takes a second,
// deliberate tap on a card that says what it does; a tap anywhere else
// only closes it.
static void card_forget_do(void)
{
    // Not forgotten: the refusal stands, and the owner can tap again.
    if (kiss_cardtask_forget_card() != 0)
        return;
    card_flags_reset();
    kiss_cardtask_begin();               // the next card is taken as new
    s_card_shown = -1;
}

static void card_forget_cb(lv_event_t *e)
{
    (void)e;
    wt_explain_t x = {
        .title  = tr(STR_CD_FORGET_T),
        .icon   = LV_SYMBOL_WARNING,
        // Which card goes: FORGET OLD CARD forgets only this kind.
        .cap    = tr(STR_W_CARD_BTN),
        .val    = tr(kiss_cardtask_kind() == CT_SEEDKEEPER ? STR_CD_SK_T
                                                           : STR_CD_SATO_T),
        .body   = tr(STR_CD_FORGET_B),
        .ok_txt = tr(STR_CD_FORGET),
        .sev    = WT_SEV_WARN,
        .on_ok  = card_forget_do,
    };
    wt_explain_open(s_scr, &x);
}

static void card_poll_cb(lv_timer_t *t);

static void card_seed_pick_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    kiss_cardtask_load(i);
}

static void card_seed_more_cb(lv_event_t *e)
{
    (void)e;
    int pages = (kiss_cardtask_seed_count() + 2) / 3;
    s_sk_page = pages ? (s_sk_page + 1) % pages : 0;
    s_card_shown_detail = -1;            // redraw on the next poll
}

// The owner's own labels, untrusted text the card lists; an entry with none
// is named by its place.
static void card_seed_rows(int n)
{
    static char names[3][SK_ROW_NAME];
    int first = s_sk_page * 3;
    if (first >= n) first = s_sk_page = 0;
    for (int r = 0; r < 3 && first + r < n; r++) {
        int i = first + r;
        const char *l = kiss_cardtask_seed_label(i);
        if (l && *l) snprintf(names[r], sizeof names[r], "%s", l);
        else snprintf(names[r], sizeof names[r], tr(STR_CD_SK_NONAME_FMT), i + 1);
        wt_row_x(s_scr, WT_ICON_KEY, names[r], NULL, NULL, NULL, NULL, WT_INK,
                 false, WT_CHOICE_X, SETUP_CHOICE_Y(r), WT_CHOICE_W,
                 SETUP_CHOICE_H, card_seed_pick_cb, (void *)(intptr_t)i);
    }
    if (n > 3)
        wt_arrow_action(s_scr, tr(STR_H_MORE), false, true, WT_ACT_X,
                        WT_ACTION_Y, SX(320), false, card_seed_more_cb, NULL);
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_BACK_X,
                    WT_ACTION_Y, SX(140), true, card_back_cb, NULL);
}

// Has the card in the reader answered as the kind the owner picked? Only then
// does the title name it: before that there is no card, or not a known one.
static bool card_known(kiss_ct_state st, int detail)
{
    switch (st) {
    case CT_NEED_PIN:
    case CT_UNLOCKING:
    case CT_READY:
    case CT_LOADING:
    case CT_LOADED:
        return true;
    case CT_FAILED:
        return detail == CT_E_BLANK || detail == CT_E_BLOCKED ||
               detail == CT_E_TWO_FA;
    default:
        return false;
    }
}

static void card_screen(void)
{
    kiss_ct_state st = kiss_cardtask_state();
    int detail = kiss_cardtask_detail();
    bool fake = st == CT_FAILED && detail == CT_E_NOT_GENUINE;
    bool other = st == CT_FAILED && detail == CT_E_OTHER_CARD;
    bool fresh = st == CT_READY && (detail & CT_R_NEW) && !s_card_new_ok;
    bool sk = card_sk();
    bool known = card_known(st, detail);
    mk_screen(tr(fake ? STR_CD_E_FAKE_T : other ? STR_CD_E_OTHER_T
                 : fresh ? STR_CD_NEW_T : !known ? STR_W_CARD_BTN
                 : sk ? STR_CD_SK_T : STR_CD_SATO_T),
              fake || other || known ? tr(sk ? STR_CD_SK_S : STR_CD_S) : NULL);
    // SeedKeeper, the card confirmed, more than one set of seed words on it:
    // the owner picks one, three to a page.
    int nseeds = sk && st == CT_READY && !fresh && !s_sk_failed
                 ? kiss_cardtask_seed_count() : 0;
    if (nseeds > 1) {
        card_seed_rows(nseeds);
        s_card_shown = (int)st;
        s_card_shown_detail = detail;
        if (!s_card_tmr)
            s_card_tmr = lv_timer_create(card_poll_cb, 150, NULL);
        return;
    }
    // One framed box, the shape the sign screen's empty states use: a mark,
    // then the sentence. Amber is for the MARK alone, the caution glyph a
    // refusal wears; the words are ink, and while the card is being reached
    // the mark is the key, in the accent.
    static char buf[160];
    bool bad = st == CT_FAILED || st == CT_REMOVED || st == CT_LOADED ||
               s_sk_failed || fresh || (sk && st == CT_READY && nseeds == 0);
    lv_obj_t *box = wt_card(s_scr, WT_LANE_X, SY(116), WT_LANE_W, SY(236));
    lv_obj_t *ic = wt_lbl(box, bad ? LV_SYMBOL_WARNING : WT_ICON_KEY, 0, 0,
                          wt_font28(), bad ? WARN_COL : wt_accent());
    if (!bad)
        lv_obj_add_flag(ic, WT_FLAG_ACCENT);
    lv_obj_align(ic, LV_ALIGN_TOP_LEFT, SX(28), SY(26));
    // 540, under the 560 the overlap gate calls a wall: a refusal is a
    // sentence or two, and a box drawn round a full-width paragraph reads as
    // one.
    s_card_body = wt_note(box, card_text(st, detail, buf, sizeof buf), SX(76),
                          SY(22), SX(540), SY(236) - SY(44));
    lv_obj_set_style_text_color(s_card_body, INK_COL, 0);
    int shape = card_shape(st, detail);
    if (shape == 3)
        wt_arrow_action(s_scr, tr(STR_CD_USE_CARD), false, true, WT_ACT_X,
                        WT_ACTION_Y, SX(320), false, card_use_cb, NULL);
    else if (shape == 4)
        wt_arrow_action(s_scr, tr(STR_CD_FORGET), false, true, WT_ACT_X,
                        WT_ACTION_Y, SX(320), false, card_forget_cb, NULL);
    else if (shape == 1)
        wt_arrow_action(s_scr, tr(STR_CD_ENTER_PIN), false, true, WT_ACT_X,
                        WT_ACTION_Y, SX(320), false, card_pin_open_cb, NULL);
    else if (shape == 2)
        wt_arrow_action(s_scr, tr(STR_C_TRY_AGAIN), false, true, WT_ACT_X,
                        WT_ACTION_Y, SX(320), false, card_retry_cb, NULL);
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_BACK_X,
                    WT_ACTION_Y, SX(140), true, card_back_cb, NULL);
    s_card_shown = (int)st;
    s_card_shown_detail = detail;
    if (!s_card_tmr)
        s_card_tmr = lv_timer_create(card_poll_cb, 150, NULL);
}

static void card_poll_cb(lv_timer_t *t)
{
    (void)t;
    kiss_ct_state st = kiss_cardtask_state();
    int detail = kiss_cardtask_detail();
    if (st == CT_READY && (!(detail & CT_R_NEW) || s_card_new_ok) && !card_sk()) {
        void (*cb)(void) = s_card_done;
        close_all();
        if (cb) cb();                    // main.c opens the card session
        return;
    }
    // SeedKeeper, the card confirmed: one set of seed words is read at once;
    // several wait for the owner to pick (card_seed_rows).
    if (st == CT_READY && (!(detail & CT_R_NEW) || s_card_new_ok) && card_sk() &&
        !s_sk_failed && kiss_cardtask_seed_count() == 1) {
        kiss_cardtask_load(0);
        return;
    }
    // The words are here: into RAM for this session only, the card closed,
    // and main.c asks for the passphrase.
    if (st == CT_LOADED && detail == 0 && !s_sk_failed) {
        int rc = kiss_cardtask_take_words(s_sk_words, sizeof s_sk_words);
        if (rc == 0)
            rc = kiss_seed_open_temp(s_sk_words);
        kiss_wipe(s_sk_words, sizeof s_sk_words);
        kiss_cardtask_cancel();
        if (rc == 0) {
            void (*cb)(void) = s_seedcard_done;
            close_all();
            if (cb) cb();
            return;
        }
        s_sk_failed = true;
        card_screen();
        return;
    }
    // A PIN came back wrong: the worker is waiting for another one.
    if (st == CT_NEED_PIN && s_card_shown == CT_UNLOCKING)
        s_card_wrong = true;
    if (st == (kiss_ct_state)s_card_shown && detail == s_card_shown_detail)
        return;
    bool open_pin = st == CT_NEED_PIN && !s_card_wrong;
    card_screen();                       // the sentence and its mark change together
    if (open_pin && !kiss_ui_active())
        kiss_ui_card_pin_open(card_pin_check, card_pin_done, card_pin_cancel);
}

static void card_kind_cb(lv_event_t *e)
{
    kiss_cardtask_set_kind((int)(intptr_t)lv_event_get_user_data(e));
    card_flags_reset();
    kiss_cardtask_begin();
    card_screen();
}

// Which card: the two applets keep the seed in different places, and the
// row says where before anything is asked of the card.
static void card_kind_screen(void)
{
    mk_screen(tr(STR_W_CARD_BTN), tr(STR_CD_KIND_S));
    static const char *const ICON[2] = { WT_ICON_SIGN, WT_ICON_KEY };
    const int LBL[2] = { STR_CD_SATO_ROW, STR_CD_SK_ROW };
    const char *const SUB[2] = { tr(STR_CD_SATO_NOTE), tr(STR_CD_SK_NOTE) };
    const lv_font_t *f = wt_row_sub_font(SUB, 2, WT_CHOICE_W, SETUP_CHOICE_H,
                                         true, true);
    for (int k = 0; k < 2; k++)
        wt_row_x(s_scr, ICON[k], tr(LBL[k]), SUB[k], f, NULL, NULL, WT_INK,
                 false, WT_CHOICE_X, SETUP_CHOICE_Y(k), WT_CHOICE_W,
                 SETUP_CHOICE_H, card_kind_cb,
                 (void *)(intptr_t)(k ? CT_SEEDKEEPER : CT_SATOCHIP));
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_BACK_X,
                    WT_ACTION_Y, SX(140), true, card_kind_back_cb, NULL);
}

static void card_open_cb(lv_event_t *e)
{
    (void)e;
    card_kind_screen();
}

// ---- configured SD wallet: card/file gate before passphrase entry ----
// A missing card is not "no wallet". This screen is intentionally separate
// from the first-boot chooser so the user can retry hot-plugging the card or
// explicitly start recovery, but can never create over the wallet by accident.
static const char *sd_problem_body(int rc)
{
    switch (rc) {
    case WSEED_ERR_SD_CORRUPT:     return tr(STR_W_SD_CORRUPT_B);
    case WSEED_ERR_SD_IO:          return tr(STR_W_SD_IO_B);
    default:                       return tr(STR_W_SD_MISSING_B);
    }
}

static void sd_problem_screen(int rc);

static void sd_retry_cb(lv_event_t *e)
{
    (void)e;
    int rc = kiss_setup_sd_status();
    if (rc != WSEED_OK) {
        sd_problem_screen(rc);       // redraws with the exact current failure
        return;
    }
    void (*cb)(void) = s_done;
    close_all();
    if (cb) cb();                    // ordinary one-passphrase login
}

static void sd_recover_cb(lv_event_t *e)
{
    (void)e;
    close_all();
    kiss_begin_setup();            // full restore + type-twice setup ritual
}

static void sd_problem_back_cb(lv_event_t *e)
{
    (void)e;
    close_all();                     // underlying game remains available
}

static void sd_problem_screen(int rc)
{
    s_sd_problem = rc;
    mk_screen(tr(STR_W_SD_MISSING_T), tr(STR_W_SD_MISSING_S));
    mk_body(sd_problem_body(s_sd_problem), SX(48), SY(132), SX(704), SY(226),
            s_sd_problem == WSEED_ERR_SD_MISSING ? MUT_COL : WARN_COL);

    // TRY AGAIN at 48, the recovery path in the middle, the way out in the
    // corner -- the same three-up lane split the boxes used.
    lv_obj_t *retry =
        wt_arrow_action(s_scr, tr(STR_C_TRY_AGAIN), false, true, WT_ACT_X,
                        WT_ACTION_Y, SX(240), false, sd_retry_cb, NULL);
    lv_obj_t *mid =
        wt_arrow_action(s_scr, tr(STR_W_RESTORE_FROM_WORDS), false, false,
                        SX(310), WT_ACTION_Y, SX(280), false, sd_recover_cb,
                        NULL);
    lv_obj_t *back =
        wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, WT_EXIT_X,
                        WT_ACTION_Y, SX(140), true, sd_problem_back_cb, NULL);
#if !KISS_NARROW
    (void)retry; (void)mid; (void)back;
#else
    // The middle one is CENTRED between its neighbours where its fixed x would
    // meet either of them. Three content-sized words on a 424 px band have the
    // room, but not at the wide canvas's x: POKUŠAJ PONOVNO ran into OBNOVI.
    // Measured from the words, not the boxes -- the corners' boxes are padded
    // out to the panel edges.
    {
        lv_obj_update_layout(s_scr);
        const int l = lv_obj_get_x(retry) + lv_obj_get_width(retry) -
                      lv_obj_get_style_pad_right(retry, LV_PART_MAIN);
        const int r = lv_obj_get_x(back) +
                      lv_obj_get_style_pad_left(back, LV_PART_MAIN);
        const int mx = lv_obj_get_x(mid), mw = lv_obj_get_width(mid);
        if (mx < l + SX(20) || mx + mw > r - SX(20))
            lv_obj_set_x(mid, l + (r - l - mw) / 2);
    }
#endif
}

void kiss_setup_open_load(lv_obj_t *parent, void (*done_cb)(void))
{
    if (s_scr) return;
    kiss_ui_ensure_indev();
    s_parent = parent;
    s_done = done_cb;
    s_restore = true;
    s_verify = false;
    s_session_owned = false;      // before any login: never the lock's
    s_load = true;
    wipe_state();
    load_screen();
}

void kiss_setup_open_sd_missing(lv_obj_t *parent, int reason,
                                  void (*done_cb)(void))
{
    if (s_scr) return;
    kiss_ui_ensure_indev();
    s_parent = parent;
    s_done = done_cb;
    s_restore = false;
    s_verify = false;
    s_session_owned = false;      // before any login: never the lock's
    s_load = false;
    wipe_state();
    sd_problem_screen(reason);
}

#ifdef SIMULATOR
// Test seam, simulator only: the walk's stand in seed staging never refuses a
// checksum, so this opens the refusal on the sim's twelve words the way a
// restore that typed them would reach it.
void kiss_setup_test_check_screen(lv_obj_t *parent, void (*done_cb)(void))
{
    s_parent = parent;
    s_done = done_cb;
    s_restore = true;
    s_verify = false;
    s_cards = false;
    s_count = 12;
    for (s_nw = 0; s_nw < 12; s_nw++) {
        const char *w = NULL;
        kiss_seed_word(s_nw, &w);
        snprintf(s_w[s_nw], sizeof s_w[0], "%s", w ? w : "");
    }
    check_screen(false);
}

// The same words, handed to store_and_finish as a typed restore would.
void kiss_setup_test_store_words(lv_obj_t *parent, void (*done_cb)(void))
{
    s_parent = parent;
    s_done = done_cb;
    s_restore = true;
    s_verify = false;
    s_cards = false;
    s_count = 12;
    for (s_nw = 0; s_nw < 12; s_nw++) {
        const char *w = NULL;
        kiss_seed_word(s_nw, &w);
        snprintf(s_w[s_nw], sizeof s_w[0], "%s", w ? w : "");
    }
    store_and_finish();
}
#endif

#ifdef SIMULATOR
// Test seam, simulator only. The first screen of setup on a keyless signer has
// no CANCEL on purpose -- there is nothing to cancel to -- so the walk that
// proves that has no way to dismiss it afterwards. Every other close on this
// screen is a control the owner presses, and the whole point of the stop is
// that one of them is gone.
void kiss_setup_close_for_test(void) { close_all(); }
#endif

// The lock's close, the shape kiss_duress_ui_lock_close has: drop the screen
// AND the done callback, wipe what was typed and any backup waiting for its
// password. Only for a wizard a session opened (session_owned at
// kiss_setup_open_verify); a setup or a restore is left alone. Its
// done callback leads back to the seed words page, and fired on a locked
// signer that was a way to the words with nobody logged in.
void kiss_setup_lock_close(void)
{
    // The typed words of a passphrase leg go on every lock: after one, the
    // leg can only refuse (the session it checks against has ended).
    verify_words_wipe();
    if (!s_scr || !s_session_owned) return;
    s_done = NULL;
    kef_wipe_env();
    close_all();
}

void kiss_setup_open(lv_obj_t *parent, void (*done_cb)(void))
{
    if (s_scr) return;
    kiss_ui_ensure_indev();          // wizard can be the first touch UI ever
    s_parent = parent;
    s_done = done_cb;
    s_restore = false;
    s_verify = false;
    s_session_owned = false;      // a setup: never the lock's
    wipe_state();
    choose_screen();
}

void kiss_setup_open_verify(lv_obj_t *parent, void (*done_cb)(void),
                            bool with_pass, bool session_owned)
{
    if (s_scr) return;                 // refused: nothing here is relabelled
    kiss_ui_ensure_indev();
    // This request's answer starts at "not verified", before anything can
    // fail: a seed read that fails below calls done_cb, and the caller reads
    // these two to decide whether to mark the paper as checked. Left as the
    // last check set them, a card that had gone handed back an earlier
    // success for words nobody typed.
    s_verify_ok = false;
    s_verify_full = false;
    // The seed first: with nothing to check no wizard is made, and nothing
    // of this request (its owner, its return) is left behind for the next.
    char words[WSEED_MAX_MNEMONIC];
    if (kiss_seed_load(words, sizeof words) != 0) {   // no seed: nothing to check
        s_verify = false;
        s_session_owned = false;
        s_done = NULL;
        if (done_cb) done_cb();
        return;
    }
    s_parent = parent;
    s_done = done_cb;
    s_restore = true;                  // reuse the restore word-entry keypad
    s_verify = true;
    s_session_owned = session_owned;
    s_verify_ok = false;
    s_verify_pass = with_pass;
    s_verify_full = false;
    s_verify_gen = kiss_session_generation();
    wipe_state();
    verify_words_wipe();
    int n = 1;                                          // fix the entry length to the
    for (char *p = words; *p; p++) if (*p == ' ') n++;  // stored seed's word count
    kiss_wipe(words, sizeof words);
    // Entry holds 24 words (s_w). A stored phrase outside 12..24 cannot be
    // typed here, so there is nothing this screen can check.
    if (n < 12 || n > 24) {
        s_verify = false;
        s_session_owned = false;
        s_done = NULL;
        if (done_cb) done_cb();
        return;
    }
    s_count = n;
    verify_intro_screen();
}
