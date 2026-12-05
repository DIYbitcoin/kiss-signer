// SEARCH BY FINGERPRINT screens and the worker that searches (see kiss_fpfind.h).
#include "kiss_fpfind.h"

#include <stdio.h>
#include <string.h>

#include "i18n.h"
#include "kiss_lastword.h"   // a word by index, the sim's list included
#include "kiss_seed.h"
#include "kiss_theme.h"
#include "kiss_wipe.h"

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif

static bool s_active;
static lv_obj_t *s_scr;
static char s_words[WSEED_MAX_MNEMONIC];
static char s_code[9];
static int s_ncode;
static bool (*s_found_cb)(const char *m);
static void (*s_back_cb)(void);
static lv_obj_t *s_code_lbl, *s_go, *s_pct, *s_fill, *s_left;
static lv_timer_t *s_timer;
static uint32_t s_t0;
static bool s_pending;          // SEARCH waits for a stopped search to end

// The search state is the worker's alone while the state is not IDLE: the
// screens read the progress snapshot below, and touch s_fs only once the
// worker has let go. Who wipes s_fs is settled by one compare and swap on the
// state: a STOP that turns RUNNING into CANCEL leaves the wipe to the worker,
// and a worker that finds CANCEL where it left RUNNING wipes before it goes.
// Either way exactly one side wipes, whichever moved first.
enum { ST_IDLE, ST_RUNNING, ST_CANCEL };
static kiss_fpsearch_t s_fs;
static int s_state;
static uint32_t s_prog_next, s_prog_derived;   // the worker's counters, published
static uint32_t s_prog_total;                  // set before the worker starts
static uint8_t s_prog_n;

static int state(void) { return __atomic_load_n(&s_state, __ATOMIC_ACQUIRE); }
static bool running(void) { return state() != ST_IDLE; }
static bool state_move(int from, int to)
{
    return __atomic_compare_exchange_n(&s_state, &from, to, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static void progress_publish(void)
{
    __atomic_store_n(&s_prog_next, s_fs.next, __ATOMIC_RELEASE);
    __atomic_store_n(&s_prog_derived, s_fs.derived, __ATOMIC_RELEASE);
}
// The worker's last move: idle with the answer, or, cancelled, idle with
// nothing left. Called once, by whoever ran the last step.
static void search_end(void)
{
    if (!state_move(ST_RUNNING, ST_IDLE)) {      // a STOP came first
        kiss_fpsearch_wipe(&s_fs);
        __atomic_store_n(&s_state, ST_IDLE, __ATOMIC_RELEASE);
    }
}

#ifdef ESP_PLATFORM
// CPU1, one below the display loop, the way the session's own derivation
// runs beside it. One key derivation a step, then a tick to the idle task.
static void worker(void *arg)
{
    (void)arg;
    while (state() == ST_RUNNING && !kiss_fpsearch_step(&s_fs, 1)) {
        progress_publish();
        vTaskDelay(1);
    }
    search_end();
    vTaskDelete(NULL);
}

static bool worker_start(void)
{
    UBaseType_t p = uxTaskPriorityGet(NULL);
    __atomic_store_n(&s_state, ST_RUNNING, __ATOMIC_RELEASE);
    if (xTaskCreatePinnedToCore(worker, "kissfind", 8192, NULL,
                                p > 1 ? p - 1 : 1, NULL, 1) != pdPASS) {
        __atomic_store_n(&s_state, ST_IDLE, __ATOMIC_RELEASE);
        return false;
    }
    return true;
}
#else
// No second core: the screen's timer runs the steps.
static bool worker_start(void)
{
    __atomic_store_n(&s_state, ST_RUNNING, __ATOMIC_RELEASE);
    return true;
}
static void sim_step(void)
{
    if (!running()) return;
    if (state() == ST_RUNNING && !kiss_fpsearch_step(&s_fs, 6)) {
        progress_publish();
        return;
    }
    search_end();
}
#endif

// ---- screens ----------------------------------------------------------------

static void screen_drop(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    if (s_scr) {
        lv_obj_add_flag(s_scr, LV_OBJ_FLAG_HIDDEN);
        wt_label_scrub(s_scr);
        lv_obj_delete_async(s_scr);
        s_scr = NULL;
    }
    s_code_lbl = s_go = s_pct = s_fill = s_left = NULL;
}

static lv_obj_t *screen_new(const char *title, const char *sub)
{
    screen_drop();
    s_scr = wt_screen(lv_screen_active(), title, sub);
    wt_chrome_head(s_scr);
    // Clickable, so a tap anywhere stops here and never reaches the screen
    // underneath, whose actions stage or commit seed words.
    lv_obj_add_flag(s_scr, LV_OBJ_FLAG_CLICKABLE);
    return s_scr;
}

// Every way out of a search comes here: STOP, BACK from an answer, close.
// A worker still running, or still draining an earlier STOP, owns s_fs and
// wipes it itself; only an idle one is wiped here.
static void stop_search(void)
{
    s_pending = false;
    if (!state_move(ST_RUNNING, ST_CANCEL) && state() == ST_IDLE)
        kiss_fpsearch_wipe(&s_fs);
#ifndef ESP_PLATFORM
    sim_step();                          // no worker here: it ends at once
#endif
}

static void wipe_all(void)
{
    stop_search();
    kiss_wipe(s_words, sizeof s_words);
    kiss_wipe(s_code, sizeof s_code);
    s_ncode = 0;
}

void kiss_fpfind_close(void)
{
    if (!s_active) return;
    screen_drop();
    wipe_all();
    s_found_cb = NULL;
    s_back_cb = NULL;
    s_active = false;
}

bool kiss_fpfind_active(void) { return s_active; }

static void leave_back(void)
{
    void (*cb)(void) = s_back_cb;
    kiss_fpfind_close();
    if (cb) cb();
}

static void entry_draw(void);

// -- the code ------------------------------------------------------------------

static void code_show(void)
{
    if (!s_code_lbl) return;
    char t[16];
    for (int i = 0, o = 0; i < 8; i++) {
        if (i == 4) t[o++] = ' ';
        t[o++] = i < s_ncode ? s_code[i] : '_';
        t[o] = 0;
    }
    lv_label_set_text(s_code_lbl, t);
    if (s_go) {
        const bool ready = s_ncode == 8;
        lv_obj_set_style_opa(s_go, ready ? LV_OPA_COVER : LV_OPA_40, 0);
        if (ready) lv_obj_add_flag(s_go, LV_OBJ_FLAG_CLICKABLE);
        else       lv_obj_remove_flag(s_go, LV_OBJ_FLAG_CLICKABLE);
    }
}

static void key_cb(lv_event_t *e)
{
    const int v = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_ncode >= 8 || v < 0 || v > 15) return;
    s_code[s_ncode++] = "0123456789ABCDEF"[v];
    s_code[s_ncode] = 0;
    code_show();
}

static void del_cb(lv_event_t *e)
{
    (void)e;
    if (s_ncode > 0) s_code[--s_ncode] = 0;
    code_show();
}

static void entry_back_cb(lv_event_t *e) { (void)e; leave_back(); }

static int hexv(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static bool code_bytes(uint8_t fp[4])
{
    if (s_ncode != 8) return false;
    for (int i = 0; i < 4; i++) {
        const int a = hexv(s_code[2 * i]), b = hexv(s_code[2 * i + 1]);
        if (a < 0 || b < 0) return false;
        fp[i] = (uint8_t)(a << 4 | b);
    }
    return true;
}

// -- the answer ----------------------------------------------------------------

static void use_cb(lv_event_t *e);

static void answer_back_cb(lv_event_t *e) { (void)e; stop_search(); entry_draw(); }

static lv_obj_t *card_line(lv_obj_t *card, const char *txt, int y,
                           const lv_font_t *f, lv_color_t col)
{
    lv_obj_t *l = wt_lbl(card, txt, SX(18), y, f, col);
    lv_obj_set_width(l, SX(668));
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    return l;
}

// One fix as the line that says it: "word #7 is worth", or the swap.
static void fix_line(const kiss_fix_t *f, char *out, size_t n)
{
    if (f->kind == KISS_FIX_SWAP) {
        snprintf(out, n, tr(STR_W_FIND_SWAP_FMT), f->pos + 1, f->pos + 2);
    } else {
        const char *now = kiss_lastword_word(f->word);
        snprintf(out, n, tr(STR_W_FIND_WORD_FMT), f->pos + 1, now ? now : "?");
    }
}

static void found_draw(void)
{
    lv_obj_t *scr = screen_new(tr(STR_W_FIND_OK_T), NULL);
    lv_obj_t *card = wt_card(scr, SX(48), SY(104), SX(704), SY(196));
    char a[96], b[96], c[64];
    const kiss_fix_t f = s_fs.fix;
    const bool two = s_fs.nfix == 2;
    fix_line(&f, a, sizeof a);
    if (two) fix_line(&s_fs.fix2, b, sizeof b);
    else if (f.kind == KISS_FIX_SWAP) b[0] = 0;
    else {
        const char *was = kiss_lastword_word(s_fs.idx[f.pos]);
        snprintf(b, sizeof b, tr(STR_W_FIND_WAS_FMT), was ? was : "?");
    }
    char code[10];
    snprintf(code, sizeof code, "%.4s %.4s", s_code, s_code + 4);
    snprintf(c, sizeof c, tr(STR_W_FIND_CODE_FMT), code);
    // Two fixes share the card one rung down, each on its own line.
    card_line(card, a, SY(18), two ? wt_font28() : wt_font34(), wt_accent());
    if (b[0]) card_line(card, b, two ? SY(68) : SY(76), two ? wt_font28() : wt_font23(),
                        two ? wt_accent() : WT_MUT);
    card_line(card, c, SY(130), wt_font23(), WT_INK);
    kiss_wipe(a, sizeof a);
    kiss_wipe(b, sizeof b);
    wt_arrow_action(scr, tr(STR_C_BACK), true, false, WT_BACK_X, WT_ACTION_Y,
                    SX(140), true, answer_back_cb, NULL);
    wt_arrow_action(scr, tr(STR_W_FIND_USE), false, true, WT_ACT_X, WT_ACTION_Y,
                    SX(260), false, use_cb, NULL);
}

static void none_draw(const char *title, const char *body)
{
    lv_obj_t *scr = screen_new(title, NULL);
    // The code in its card, the sentence about it under the card: a card
    // drawn round a paragraph is only a box.
    lv_obj_t *card = wt_card(scr, SX(48), SY(104), SX(704), SY(64));
    char code[10];
    snprintf(code, sizeof code, "%.4s %.4s", s_code, s_code + 4);
    card_line(card, code, SY(14), wt_font_mono28(), WT_INK);
    lv_obj_t *l = wt_lbl(scr, body, SX(48), SY(196),
                         wt_body_font(body, SX(704), SY(180)), WT_INK);
    lv_obj_set_width(l, SX(704));
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    wt_arrow_action(scr, tr(STR_C_BACK), true, false, WT_BACK_X, WT_ACTION_Y,
                    SX(140), true, answer_back_cb, NULL);
}

// The answer goes to the screen that opened this, these screens still up:
// taken, they close (the callback may have closed them already); refused,
// the owner is told so here, and the answer stays to go BACK from.
static void use_cb(lv_event_t *e)
{
    // Only from the answer on show: a retired USE button, still waiting to
    // be deleted, must not retry an answer that was refused.
    if (!s_scr || !wt_obj_within(lv_event_get_current_target(e), s_scr)) return;
    char m[WSEED_MAX_MNEMONIC];
    bool (*cb)(const char *) = s_found_cb;
    const bool ok = !running() && s_fs.found
                    && kiss_fpsearch_words(&s_fs, m, sizeof m) == 0;
    const bool taken = ok && cb && cb(m);
    kiss_wipe(m, sizeof m);
    if (taken) kiss_fpfind_close();
    else if (s_active) none_draw(tr(STR_W_STAGE_FAIL_T), tr(STR_W_FIND_NOT_TAKEN_B));
}

// -- the search ----------------------------------------------------------------

// Tries that reach a key derivation are about one in 16 of the changes on 12
// seed words (one in 256 on 24): the checksum bits. The swaps and the look
// alike pass, which come first, are a few dozen derivations; after them every
// place in the order is one real try, the small mistakes and then every other
// word, so the time left is the tries left at the rate measured so far.
static void progress_show(void)
{
    if (!s_pct) return;
    if (s_pending) {                      // not started: nothing to measure
        lv_label_set_text(s_pct, "0%");
        if (s_fill) lv_obj_set_width(s_fill, 1);
        lv_label_set_text(s_left, tr(STR_W_FIND_LEFT_WAIT));
        return;
    }
    const uint32_t n = s_prog_n ? s_prog_n : 12;
    const uint32_t next = __atomic_load_n(&s_prog_next, __ATOMIC_ACQUIRE);
    const uint32_t derived = __atomic_load_n(&s_prog_derived, __ATOMIC_ACQUIRE);
    const uint32_t last = (n - 1) + n * 2048u;        // where the small mistakes start
    const uint32_t per = n == 24 ? 256u : 16u;
    const uint32_t all = (s_prog_total > last ? s_prog_total - last : 0) / per;
    const uint32_t from = next > last ? next : last;
    const uint32_t left = (s_prog_total > from ? s_prog_total - from : 0) / per;
    int pct = all ? (int)(100u * (all - (left < all ? left : all)) / all) : 0;
    if (pct > 99) pct = 99;
    char t[48];
    snprintf(t, sizeof t, "%d%%", pct);
    lv_label_set_text(s_pct, t);
    if (s_fill) lv_obj_set_width(s_fill, SX(668) * pct / 100 + 1);
    const uint32_t ms = lv_tick_elaps(s_t0);
    if (derived < 3 || ms < 3000) {
        lv_label_set_text(s_left, tr(STR_W_FIND_LEFT_WAIT));
    } else {
        const uint32_t secs = (uint32_t)((uint64_t)left * ms / derived / 1000u);
        if (secs < 60) lv_label_set_text(s_left, tr(STR_W_FIND_LEFT_SOON));
        else {
            snprintf(t, sizeof t, tr(STR_W_FIND_LEFT_FMT), (int)((secs + 59) / 60));
            lv_label_set_text(s_left, t);
        }
    }
}

static bool search_begin(void)
{
    uint8_t fp[4];
    if (!code_bytes(fp)) return false;
    bool ok = kiss_fpsearch_init(&s_fs, s_words, fp) == 0;
    if (ok) {
        s_prog_n = s_fs.n;
        s_prog_total = s_fs.total;
        progress_publish();
        ok = worker_start();
    }
    kiss_wipe(fp, sizeof fp);
    if (!ok) kiss_fpsearch_wipe(&s_fs);
    s_t0 = lv_tick_get();
    return ok;
}

static void tick_cb(lv_timer_t *t)
{
    (void)t;
#ifndef ESP_PLATFORM
    sim_step();
#endif
    if (s_pending) {
        if (running()) return;           // the stopped one is still ending
        s_pending = false;
        if (!search_begin()) {
            none_draw(tr(STR_W_FIND_ERR_T), tr(STR_W_FIND_ERR_B));
            return;
        }
    }
    if (running()) { progress_show(); return; }
    if (s_fs.found) found_draw();
    else if (s_fs.failed) none_draw(tr(STR_W_FIND_ERR_T), tr(STR_W_FIND_ERR_B));
    else none_draw(tr(STR_W_FIND_NONE_T), tr(STR_W_FIND_NONE_B));
}

static void stop_cb(lv_event_t *e) { (void)e; stop_search(); entry_draw(); }

static void run_draw(void)
{
    lv_obj_t *scr = screen_new(tr(STR_W_FIND_RUN_T), tr(STR_W_FIND_RUN_S));
    lv_obj_t *card = wt_card(scr, SX(48), SY(104), SX(704), SY(150));
    s_pct = wt_lbl(card, "0%", SX(18), SY(14), wt_font_mono28(), WT_INK);
    lv_obj_t *trough = lv_obj_create(card);
    lv_obj_remove_style_all(trough);
    lv_obj_set_pos(trough, SX(18), SY(64));
    lv_obj_set_size(trough, SX(668), SY(14));
    lv_obj_set_style_radius(trough, 2, 0);
    lv_obj_set_style_bg_color(trough, WT_DIV, 0);
    lv_obj_set_style_bg_opa(trough, LV_OPA_COVER, 0);
    lv_obj_remove_flag(trough, LV_OBJ_FLAG_CLICKABLE);
    s_fill = lv_obj_create(trough);
    lv_obj_remove_style_all(s_fill);
    lv_obj_set_size(s_fill, 1, SY(14));
    lv_obj_set_style_radius(s_fill, 2, 0);
    lv_obj_set_style_bg_color(s_fill, wt_accent(), 0);
    lv_obj_set_style_bg_opa(s_fill, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_fill, LV_OBJ_FLAG_CLICKABLE);
    s_left = wt_lbl(card, tr(STR_W_FIND_LEFT_WAIT), SX(18), SY(96), wt_font23(), WT_MUT);
    lv_obj_t *n = wt_lbl(scr, tr(STR_W_FIND_RUN_NOTE), SX(48), SY(276),
                         wt_body_font(tr(STR_W_FIND_RUN_NOTE), SX(704), SY(100)), WT_MUT);
    lv_obj_set_width(n, SX(704));
    lv_label_set_long_mode(n, LV_LABEL_LONG_WRAP);
    wt_arrow_action(scr, tr(STR_W_FIND_STOP), true, false, WT_BACK_X, WT_ACTION_Y,
                    SX(140), true, stop_cb, NULL);
    s_timer = lv_timer_create(tick_cb, 250, NULL);
    progress_show();
}

static void go_cb(lv_event_t *e)
{
    (void)e;
    uint8_t fp[4];
    if (!code_bytes(fp)) return;
    // The typed seed words may give the fingerprint already: nothing to
    // search for. Seed words that could not be judged are not searched past.
    const int typed = kiss_fpsearch_typed(s_words, fp);
    kiss_wipe(fp, sizeof fp);
    if (typed < 0) { none_draw(tr(STR_W_FIND_ERR_T), tr(STR_W_FIND_ERR_B)); return; }
    if (typed) { none_draw(tr(STR_W_FIND_SAME_T), tr(STR_W_FIND_SAME_B)); return; }
    s_pending = true;
    run_draw();
}

static void entry_draw(void)
{
    lv_obj_t *scr = screen_new(tr(STR_W_FIND_T), tr(STR_W_FIND_S));
    lv_obj_t *card = wt_card(scr, SX(48), SY(104), SX(704), SY(212));
    s_code_lbl = wt_lbl(card, "", SX(18), SY(12), wt_font_mono28(), WT_INK);
    const int gap = SX(8), kw = (SX(668) - 7 * gap) / 8, kh = SY(58);
    for (int v = 0; v < 16; v++) {
        lv_obj_t *k = lv_button_create(card);
        lv_obj_set_pos(k, SX(18) + (v % 8) * (kw + gap), SY(64) + (v / 8) * (kh + SY(10)));
        lv_obj_set_size(k, kw, kh);
        lv_obj_add_event_cb(k, key_cb, LV_EVENT_CLICKED, (void *)(intptr_t)v);
        lv_obj_t *l = lv_label_create(k);
        const char d[2] = { "0123456789ABCDEF"[v], 0 };
        lv_label_set_text(l, d);
        lv_obj_set_style_text_font(l, wt_font_mono28(), 0);
        lv_obj_center(l);
    }
    wt_arrow_action(scr, tr(STR_C_BACK), true, false, WT_BACK_X, WT_ACTION_Y,
                    SX(140), true, entry_back_cb, NULL);
    wt_arrow_action(scr, tr(STR_W_DICE_UNDO), true, false, SX(330), WT_ACTION_Y,
                    SX(200), false, del_cb, NULL);
    s_go = wt_arrow_action(scr, tr(STR_W_FIND_GO), false, true, WT_ACT_X,
                           WT_ACTION_Y, SX(260), false, go_cb, NULL);
    code_show();
}

#ifdef SIMULATOR
// Test seam: a search still holds the seed words and the worker.
bool kiss_fpfind_test_running(void) { return running(); }
#endif

void kiss_fpfind_open(const char *mnemonic, bool (*found)(const char *m),
                      void (*back)(void))
{
    kiss_fpfind_close();
    if (!mnemonic) return;
    s_active = true;
    s_found_cb = found;
    s_back_cb = back;
    snprintf(s_words, sizeof s_words, "%s", mnemonic);
    entry_draw();
}
