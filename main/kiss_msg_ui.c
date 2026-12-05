// The message signing screens. See kiss_msg_ui.h.
//
// Three screens, each one decision or one fact: the request under review
// with the slide that signs it, the signature the coordinator reads back,
// and a refusal that says which rule the request broke.
//
// WHAT THE REVIEW SHOWS IS WHAT GETS SIGNED, and that is this file's whole
// job. The address is the one kiss_msg_review derived from the session's own
// keys. The message is drawn from the same bytes kiss_msg_sign is handed, cut
// into pages by this file's own line breaker, and three things are checked
// before any page is drawn:
//
//   - every character has a glyph in the face it is drawn in, so nothing
//     signed is drawn as a box or as nothing;
//   - the pages, laid end to end, are the message: every byte on exactly one
//     page, none skipped at a page or line break;
//   - each page's text, once laid out, fits inside its frame, so nothing
//     signed sits under the frame's edge.
//
// Any of the three failing is a refusal, never a best effort. The slide that
// signs exists only on the last page, and pages are reached one at a time.
#include "kiss_msg_ui.h"

#include <stdio.h>
#include <string.h>

#include "i18n.h"
#include "kiss_crypto.h"
#include "kiss_msgsign.h"
#include "kiss_theme.h"
#include "kiss_wipe.h"

static lv_obj_t *s_parent;
static lv_obj_t *s_scr;
static lv_obj_t *s_qr;
static lv_obj_t *s_slide_lbl;
static void (*s_done)(void);
static bool s_signing;
static lv_timer_t *s_sign_timer;   // the 30 ms between the slide and the signature

// The request as it was scanned. s_rv.msg points into it, and it is these
// bytes, not a copy of a copy, that kiss_msg_sign reviews again.
static char s_txt[KISS_MSG_TEXT_MAX + 1];
static size_t s_len;
static kiss_msg_review_t s_rv;
static char s_sig[KISS_MSG_SIG_LEN];

// The pages: s_pg[p] is where page p starts in the message and s_pg[s_npages]
// is its length. Fixed once per request, with the face and the frame they
// were cut for.
static uint16_t s_pg[KISS_MSG_MAX + 2];
static int s_npages, s_page;
static uint32_t s_page_t0;            // when the page on the glass was drawn
// A page stays up at least this long before the next one can replace it, so
// a double tap on NEXT PAGE, or one stroke read twice, cannot carry the owner
// past a page they never saw.
#define PAGE_HOLD_MS 300
static const lv_font_t *s_mfont;
static int s_mw, s_mh, s_mlines;      // the frame's inside, and its lines
static char s_ptxt[KISS_MSG_MAX + 64];

static void review_screen(void);

bool kiss_msg_ui_active(void) { return s_scr != NULL; }

static void drop_screen(void)
{
    if (s_qr) { wt_qr_scrub(s_qr); s_qr = NULL; }
    if (s_scr) { lv_obj_delete_async(s_scr); s_scr = NULL; }
    s_slide_lbl = NULL;
}

static void forget(void)
{
    kiss_wipe(s_txt, sizeof s_txt);
    kiss_wipe(s_ptxt, sizeof s_ptxt);
    kiss_wipe(s_sig, sizeof s_sig);
    memset(&s_rv, 0, sizeof s_rv);
    s_len = 0;
    s_npages = s_page = 0;
    s_mfont = NULL;
    // A close inside those 30 ms (the idle lock) must not leave a timer that
    // later signs, or draws over whatever screen comes next.
    if (s_sign_timer) { lv_timer_delete(s_sign_timer); s_sign_timer = NULL; }
    s_signing = false;
}

void kiss_msg_ui_close(void)
{
    forget();
    drop_screen();
    s_done = NULL;
}

static void leave_cb(lv_event_t *e)
{
    (void)e;
    if (s_signing) return;
    void (*done)(void) = s_done;
    kiss_msg_ui_close();
    if (done) done();
}

// Every one of these screens is reached from SIGN's MESSAGE tab, and the
// strip row says so.
static lv_obj_t *screen_trail(void)
{
    char trail[96];
    snprintf(trail, sizeof trail, "%s / %s", tr(STR_S_T), tr(STR_S_MSG_TAB));
    return wt_trail(s_scr, WT_ICON_SIGN, trail, false);
}

// ---- refusal ----
static void refusal_text(int rc, char *out, size_t cap)
{
    const char *t;
    switch (rc) {
    case KISS_MSG_E_LOCKED:
        t = kiss_session_card() ? tr(STR_MS_NO_CARD) : tr(STR_C_LOCKED_B);
        break;
    case KISS_MSG_E_PATH:    t = tr(STR_MS_NO_PATH); break;
    case KISS_MSG_E_NETWORK: t = tr(STR_S_STOP_NET_B); break;
    case KISS_MSG_E_EMPTY:   t = tr(STR_MS_NO_EMPTY); break;
    case KISS_MSG_E_LONG:
        snprintf(out, cap, tr(STR_MS_NO_LONG_FMT), KISS_MSG_MAX);
        return;
    case KISS_MSG_E_CHARS:   t = tr(STR_MS_NO_CHARS); break;
    case KISS_MSG_E_CHANGED: t = tr(STR_MS_NO_CHANGED); break;
    case KISS_MSG_E_FORMAT:  t = tr(STR_MS_NO_FORMAT); break;
    default:                 t = tr(STR_MS_NO_INTERNAL); break;
    }
    snprintf(out, cap, "%s", t);
}

// The refusal is its own render, under the title of the flow it stopped: a
// card naming the state, then the reason. Nothing of the request is drawn,
// and nothing that looks like a signature.
static void refusal_screen(int rc)
{
    char why[320];
    forget();
    drop_screen();
    s_scr = wt_chrome(s_parent, tr(STR_MS_T));
    screen_trail();
    lv_obj_t *card = wt_card(s_scr, WT_LANE_X, WT_LANE_Y + SY(14), WT_LANE_W,
                             SY(140));
    lv_obj_t *ic = wt_lbl(card, LV_SYMBOL_CLOSE, 0, 0, wt_font34(), WT_WARN);
    lv_obj_align(ic, LV_ALIGN_LEFT_MID, SX(28), 0);
    lv_obj_t *chip = wt_state_chip(card, tr(STR_EC_NO_T), WT_WARN);
    lv_obj_align(chip, LV_ALIGN_LEFT_MID, SX(92), 0);
    refusal_text(rc, why, sizeof why);
    wt_note(s_scr, why, WT_LANE_X, WT_LANE_Y + SY(176), WT_LANE_W, SY(90));
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(592), WT_ACTION_Y,
                    SX(160), true, leave_cb, NULL);
}

// ---- the signature: a QR, the same text beside it, and one way out ----
#if KISS_NARROW
#define QR_CARD SQ(204)
#define QR_PX   SQ(190)
#else
#define QR_CARD SQ(270)
#define QR_PX   SQ(250)
#endif
// The column right of the code: x and width.
#define COL_X (WT_LANE_X + QR_CARD + SX(28))
#define COL_W (WT_LANE_X + WT_LANE_W - COL_X)

static void signature_screen(void)
{
    drop_screen();
    s_scr = wt_chrome(s_parent, tr(STR_MS_SIG_T));
    screen_trail();
    wt_qr_card(s_scr, &s_qr, WT_LANE_X, WT_LANE_Y, QR_CARD, QR_PX);
    if (!s_qr ||
        wt_qr_update(s_qr, s_sig, (uint32_t)strlen(s_sig)) != LV_RESULT_OK) {
        refusal_screen(KISS_MSG_E_INTERNAL);
        return;
    }
    // The same 88 characters as text, for a coordinator with no camera. Cut
    // into rows here: base64 has no place a label would break it by itself.
    const lv_font_t *f = wt_font_mono18();
    int cw = lv_font_get_glyph_width(f, 'W', 0);
    int per = cw > 0 ? COL_W / cw : 0;
    if (per < 8) per = 8;
    char rows[KISS_MSG_SIG_LEN + 16];
    size_t o = 0, n = strlen(s_sig);
    for (size_t i = 0; i < n && o + 2 < sizeof rows; i++) {
        if (i && i % (size_t)per == 0) rows[o++] = '\n';
        rows[o++] = s_sig[i];
    }
    rows[o] = 0;
    lv_obj_t *t = wt_lbl(s_scr, rows, COL_X, WT_LANE_Y, f, WT_INK);
    kiss_wipe(rows, sizeof rows);
    lv_obj_update_layout(t);
    const int ny = WT_LANE_Y + lv_obj_get_height(t) + SY(14);
    wt_note(s_scr, tr(STR_MS_SIG_NOTE), COL_X, ny, COL_W,
            WT_CONTENT_BOTTOM - ny);
    wt_arrow_action(s_scr, tr(STR_C_DONE), true, false, SX(592), WT_ACTION_Y,
                    SX(160), true, leave_cb, NULL);
}

// ---- the pages ----

// How many bytes of m[0..n) the next line takes: up to and including a line
// feed, or as many characters as fit the width, broken after the last space
// when the line has one. 0 when not even one character fits.
static size_t line_take(const char *m, size_t n, const lv_font_t *f, int max_w)
{
    int w = 0;
    size_t sp = 0;
    for (size_t i = 0; i < n; i++) {
        if (m[i] == '\n')
            return i + 1;
        w += lv_font_get_glyph_width(f, (unsigned char)m[i], 0);
        if (w > max_w)
            return sp ? sp : i;
        if (m[i] == ' ')
            sp = i + 1;
    }
    return n;
}

// Cut the message into pages of `lines` lines. The page count, or -1.
static int paginate(const char *m, size_t n, const lv_font_t *f, int max_w,
                    int lines)
{
    size_t pos = 0;
    int np = 0, line = 0;
    if (lines < 1 || max_w < 1 || n == 0 || n > KISS_MSG_MAX)
        return -1;
    s_pg[0] = 0;
    while (pos < n) {
        const size_t k = line_take(m + pos, n - pos, f, max_w);
        if (k == 0)
            return -1;
        pos += k;
        if (++line == lines && pos < n) {
            s_pg[++np] = (uint16_t)pos;
            line = 0;
        }
    }
    s_pg[++np] = (uint16_t)n;
    return np;
}

// One page as the text its label draws: the page's lines, a line feed
// between them. Returns how many bytes of the message the page holds, each
// of them either a character written to out or the line feed that ended a
// line, or -1 when the lines do not end exactly where the page does.
// What this shows is every character, in order, once. Where a line ends is
// layout: a line feed in the message and a wrap draw alike, and a space at
// the end of a line draws as nothing.
static int page_text(int p, char *out, size_t cap)
{
    const char *m = s_rv.msg;
    size_t pos = s_pg[p];
    const size_t end = s_pg[p + 1];
    size_t o = 0;
    int lines = 0, held = 0;
    while (pos < end) {
        const size_t k = line_take(m + pos, s_rv.msg_len - pos, s_mfont, s_mw);
        if (k == 0 || pos + k > end || ++lines > s_mlines)
            return -1;
        if (lines > 1) {
            if (o + 1 >= cap) return -1;
            out[o++] = '\n';
        }
        const size_t vis = m[pos + k - 1] == '\n' ? k - 1 : k;
        if (o + vis >= cap)
            return -1;
        memcpy(out + o, m + pos, vis);
        o += vis;
        held += (int)k;          // vis characters and, when k > vis, the feed
        pos += k;
    }
    out[o] = 0;
    return held;
}

// Every character has a glyph that draws, in the face the message is set in.
static bool glyphs_whole(const lv_font_t *f)
{
    for (size_t i = 0; i < s_rv.msg_len; i++) {
        const unsigned char c = (unsigned char)s_rv.msg[i];
        lv_font_glyph_dsc_t g;
        if (c == '\n')
            continue;
        if (!lv_font_get_glyph_dsc(f, &g, c, 0) || g.is_placeholder ||
            g.adv_w == 0)
            return false;
        if (c != ' ' && (g.box_w == 0 || g.box_h == 0))
            return false;
    }
    return true;
}

// The pages, laid end to end, are the message: they start at its first byte,
// each starts where the one before ended, the last ends at its last, and
// each one's lines fit its label and end exactly where the page does.
static bool pages_whole(void)
{
    if (s_npages < 1 || s_pg[0] != 0 || s_pg[s_npages] != s_rv.msg_len)
        return false;
    for (int p = 0; p < s_npages; p++) {
        if (s_pg[p + 1] <= s_pg[p])
            return false;
        const int held = page_text(p, s_ptxt, sizeof s_ptxt);
        if (held < 0 || (size_t)held != (size_t)(s_pg[p + 1] - s_pg[p]))
            return false;
    }
    return true;
}

// ---- review and sign ----
static void sign_now(lv_timer_t *t)
{
    lv_timer_delete(t);
    s_sign_timer = NULL;
    int rc = kiss_msg_sign(s_txt, s_len, &s_rv, s_sig, sizeof s_sig);
    s_signing = false;
    // Signed or refused, the request has done its work: only the answer is
    // kept for the next screen.
    kiss_wipe(s_txt, sizeof s_txt);
    kiss_wipe(s_ptxt, sizeof s_ptxt);
    memset(&s_rv, 0, sizeof s_rv);
    s_len = 0;
    s_npages = s_page = 0;
    if (rc != KISS_MSG_OK) {
        refusal_screen(rc);
        return;
    }
    signature_screen();
}

static void slide_done(void *ud)
{
    (void)ud;
    // Only from the last page of a request whose pages were all cut.
    if (s_signing || s_npages < 1 || s_page != s_npages - 1) return;
    s_signing = true;
    if (s_slide_lbl) lv_label_set_text(s_slide_lbl, tr(STR_S_SIGNING));
    s_sign_timer = lv_timer_create(sign_now, 30, NULL);   // let the word paint first
}

static void page_go(int to)
{
    if (s_signing || to < 0 || to >= s_npages || to == s_page) return;
    if (lv_tick_elaps(s_page_t0) < PAGE_HOLD_MS) return;
    s_page = to;
    review_screen();
}

static void next_cb(lv_event_t *e) { (void)e; page_go(s_page + 1); }

static void gesture_cb(lv_event_t *e)
{
    const int step = wt_swipe_step(e);
    if (step) page_go(s_page + step);
}

#define FRAME_PAD_X SX(14)
#define FRAME_PAD_Y SY(10)
#define ADDR_PAD_Y  SY(6)
// Room on the trail's row for "12 of 34".
#define PAGE_NO_W   SX(150)

static void review_screen(void)
{
    drop_screen();
    s_scr = wt_chrome(s_parent, tr(STR_MS_T));
    lv_obj_t *trail = screen_trail();

    // The address this signer derived, every character of it, on a card of
    // its own: it is one of the two figures this screen is about. Under it,
    // which of this signer's addresses that is.
    char grouped[160], cap[200];
    wt_group4(s_rv.address, grouped, sizeof grouped);
    lv_obj_t *acard = wt_card(s_scr, WT_LANE_X, WT_LANE_Y, WT_LANE_W, 0);
    lv_obj_t *addr = wt_addr_spans(acard, grouped, WT_LANE_W - 2 * FRAME_PAD_X,
                                   wt_font_mono21());
    lv_obj_set_pos(addr, FRAME_PAD_X, ADDR_PAD_Y);
    lv_obj_update_layout(addr);
    const int ah = lv_obj_get_height(addr) + 2 * ADDR_PAD_Y;
    lv_obj_set_height(acard, ah);
    int y = WT_LANE_Y + ah + SY(4);

    snprintf(cap, sizeof cap,
             tr(s_rv.change ? STR_R_CHANGE_FMT : STR_R_RECV_FMT),
             (unsigned)s_rv.index);
    const lv_font_t *cf = wt_chrome18(cap);
    lv_obj_t *cl = wt_lbl(s_scr, cap, WT_LANE_X, y, cf, WT_MUT);
    lv_obj_set_width(cl, WT_LANE_W);
    lv_label_set_long_mode(cl, LV_LABEL_LONG_WRAP);
    lv_obj_update_layout(cl);
    y += lv_obj_get_height(cl) + SY(6);

    // The message's frame takes what is left above the slide's band, on
    // every page, so a page holds the same lines whether the slide is under
    // it or not.
    const int fh = WT_SLIDE_BOTTOM - y;
    lv_obj_t *frame = wt_card(s_scr, WT_LANE_X, y, WT_LANE_W, fh);

    if (s_npages == 0) {
        // First build for this request: choose the face and cut the pages.
        // A message that fits one page at the larger size is set in it.
        const lv_font_t *try[2] = { wt_font_mono23(), wt_font_mono18() };
        int np = -1;
        for (int i = 0; i < 2 && np != 1; i++) {
            s_mfont = try[i];
            s_mw = WT_LANE_W - 2 * FRAME_PAD_X;
            s_mh = fh - 2 * FRAME_PAD_Y;
            s_mlines = s_mh / lv_font_get_line_height(s_mfont);
            np = paginate(s_rv.msg, s_rv.msg_len, s_mfont, s_mw, s_mlines);
        }
        s_npages = np < 0 ? 0 : np;
        s_page = 0;
        if (!glyphs_whole(s_mfont)) {
            refusal_screen(KISS_MSG_E_CHARS);
            return;
        }
        if (!pages_whole()) {
            refusal_screen(KISS_MSG_E_INTERNAL);
            return;
        }
    }

    const int held = page_text(s_page, s_ptxt, sizeof s_ptxt);
    if (held < 0 || held != s_pg[s_page + 1] - s_pg[s_page] ||
        fh - 2 * FRAME_PAD_Y != s_mh) {
        refusal_screen(KISS_MSG_E_INTERNAL);
        return;
    }
    lv_obj_t *ml = lv_label_create(frame);
    lv_obj_set_style_text_font(ml, s_mfont, 0);
    lv_obj_set_style_text_color(ml, WT_INK, 0);
    lv_obj_set_style_text_line_space(ml, 0, 0);
    lv_obj_set_style_text_letter_space(ml, 0, 0);
    lv_obj_set_style_base_dir(ml, LV_BASE_DIR_LTR, 0);
    lv_obj_set_width(ml, LV_SIZE_CONTENT);
    // The label reads s_ptxt where it lies: no copy of the message on the
    // LVGL heap to outlive the screen, and forget() wipes the one there is.
    lv_label_set_text_static(ml, s_ptxt);
    lv_obj_set_pos(ml, FRAME_PAD_X, FRAME_PAD_Y);
    lv_obj_update_layout(ml);
    // Laid out, the page is inside its frame, or it is not shown at all.
    if (lv_obj_get_width(ml) > s_mw || lv_obj_get_height(ml) > s_mh) {
        refusal_screen(KISS_MSG_E_INTERNAL);
        return;
    }

    if (s_npages > 1) {
        // Which page this is, on the trail's row at the lane's right edge.
        // The trail gives up that much of the row so the two never share it.
        char pn[32];
        snprintf(pn, sizeof pn, tr(STR_MS_PAGE_FMT), s_page + 1, s_npages);
        lv_obj_update_layout(trail);
        const int px = WT_LANE_X + WT_LANE_W - PAGE_NO_W;
        const int tw = px - SX(12) - lv_obj_get_x(trail);
        if (tw > 0) lv_obj_set_width(trail, tw);
        const lv_font_t *pf = wt_chrome21(pn);
        lv_obj_t *pl = wt_lbl(s_scr, pn, px,
                              lv_obj_get_y(trail) +
                              (lv_obj_get_height(trail) -
                               lv_font_get_line_height(pf)) / 2,
                              pf, WT_INK);
        lv_obj_set_width(pl, PAGE_NO_W);
        lv_obj_set_style_text_align(pl, LV_TEXT_ALIGN_RIGHT, 0);
        wt_swipe_watch(s_scr, gesture_cb);
    }

    if (s_page == s_npages - 1) {
        wt_slide_t sg = {
            .txt  = tr(STR_S_HOLD_TO_SIGN),
            .held = tr(STR_G_FW_KEEP_HOLDING),
            .x    = SX(48),
            .y    = WT_ACTION_Y_SLIDE,
            .w    = SX(310),
            .done = slide_done,
            // the scanner's last frame, or the tap on NEXT PAGE, can land as
            // a press on the new screen
            .deaf_ms = 400,
        };
        lv_obj_t *bar = wt_slide(s_scr, &sg);
        s_slide_lbl = wt_slide_label(bar);
    } else {
        wt_arrow_action(s_scr, tr(STR_MS_NEXT), false, true, WT_ACT_X,
                        WT_ACTION_Y, 0, false, next_cb, NULL);
    }
    wt_arrow_action(s_scr, tr(STR_C_BACK), true, false, SX(592), WT_ACTION_Y,
                    SX(160), true, leave_cb, NULL);
    s_page_t0 = lv_tick_get();
}

void kiss_msg_ui_open(lv_obj_t *parent, const char *txt, size_t len,
                      void (*done)(void))
{
    kiss_msg_ui_close();
    s_parent = parent;
    s_done = done;
    // The scanner hands over at most its own buffer and cuts a longer code
    // short without saying so. Nothing longer than the longest request this
    // signer takes is copied or trusted: the parser names what is wrong with
    // it, and if it found nothing wrong the text is refused all the same.
    if (!txt || len > KISS_MSG_TEXT_MAX) {
        kiss_msg_req_t rq;
        int rc = kiss_msg_parse(txt, len, &rq);
        refusal_screen(rc == KISS_MSG_OK ? KISS_MSG_E_INTERNAL : rc);
        return;
    }
    memcpy(s_txt, txt, len);
    s_txt[len] = 0;
    s_len = len;
    int rc = kiss_msg_review(s_txt, s_len, &s_rv);
    if (rc != KISS_MSG_OK) {
        refusal_screen(rc);
        return;
    }
    review_screen();
}
