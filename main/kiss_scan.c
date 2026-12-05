// Step 6: scan the coordinator's QR (static, pMofN, or animated BC-UR) into a
// PSBT. While the camera is live the direct video path covers all LVGL, so
// progress is drawn INTO the video (camera_spike scan bar) and any tap cancels.
#include "kiss_scan.h"

#include <stdio.h>
#include <string.h>

#include "qr_transport.h"
#ifndef SIMULATOR
#include "camera_spike.h"
#endif

#include "i18n.h"
#include "kiss_theme.h"
#include "kiss_wipe.h"
#include "osd_strips.h"   // the decoder's states: OSD_SEARCH, OSD_SEEN, ...

// A QR that decodes cleanly but is not a transport format we know is dropped
// on the floor below (rc != 0, "some other QR in view"). That rule is right --
// a wifi QR or a URL in frame must not derail a scan -- but it makes an
// unsupported coordinator format indistinguishable from never seeing the code
// at all: the overlay just keeps saying it is looking. Logging the payload's
// first bytes is what tells those two apart.
//
// The prefix is a format tag, not content: "UR:CRYPTO-PSBT/", "cHNidP8B",
// "p1of4/". Bounded hard, and nothing here is derived from the seed.
#ifdef ESP_PLATFORM
#include "esp_log.h"
#define SCAN_LOG(...) ESP_LOGI("scan", __VA_ARGS__)
#define SCAN_PREFIX 28
#else
#define SCAN_LOG(...) ((void)0)
#endif

#define BG_COL  WT_BG
#define INK_COL WT_INK
#define MUT_COL WT_MUT
#define KEY_COL WT_KEY

static lv_obj_t *s_scr;
static lv_obj_t *s_prog, *s_hint;
// Said once per transfer, not ten times a second. An unrecognised code sits in
// frame at the decoder's full rate, and the state line is the one thing on this
// screen that moves -- rewriting it on every frame is a flicker where the point
// is a fact. Cleared when a part of a real transfer lands, so a code shown
// after a refusal still reports.
static bool s_said_wrong;

// The status line while nothing has been read. On this page the camera is a
// box beside a column of words, and the words the decoder says for itself --
// looking, found it, move back, cannot read this one -- are drawn on the video
// only when the video is the whole screen (camera_spike.c's bands). So here
// the line said "waiting for QR" through all four. An owner holding up a code
// the camera could see and not read, or one too small for it to find at all,
// was told nothing: "i get no feedback when trying to scan", from the bench,
// with a 15 mm address code that the decoder locates at 70 px across and
// reads from 100.
//
// s_live says the line is still the decoder's to write. Anything feed() or a
// camera failure writes takes the line and keeps it: a refusal is a fact about
// the code, and "waiting" must not paint over it a second later.
static bool s_live;
static int  s_live_shown;            // what the line says now, so it is written on change
static uint32_t s_seen_at;           // the last tick the decoder had a code located
static uint32_t s_search_from;       // when the current stretch of finding nothing began
static kiss_scan_task_t s_task;
// A located code drops out for a pass or two all the time, and a line that
// swapped sentences at that rate would be a flicker. It goes back to
// "waiting" only after this long with nothing located.
#define SCAN_LOST_MS   1200
// How long finding nothing stays quiet before the hint says what to change.
#define SCAN_HINT_MS   6000
// A code this much of the picture's short side, located and still unread, is
// a dense one: too many modules, not too few pixels.
#define SCAN_FILL_DENSE 150

static lv_timer_t *s_tmr;
static qrt_parser_t *s_parser;
static void (*s_on_psbt)(const uint8_t *, size_t, int);
static void (*s_on_text)(const char *, size_t);   // raw mode (verify-address)
static void (*s_on_cancel)(void);
static void *s_bus;
static uint8_t s_psbt[QRT_MAX_PSBT];

// camera-task -> LVGL handoff: one pending payload slot. If a decode lands
// while the slot is full it is dropped — animated formats repeat parts anyway.
// SPSC protocol: producer fills s_pend then release-stores the length; the
// consumer acquire-loads it, copies out, then release-stores 0. The barriers
// matter — the P4 is dual-core with a weak memory model, and a plain/volatile
// store can publish the length before the payload (torn read on the consumer).
static char s_pend[2600];
static size_t s_pend_len;            // 0 = slot empty; atomic acquire/release only

// Writes the status card's two lines. Defined with the layout it places, down
// beside the geometry; declared here because the decode path calls it.
static void scan_status(const char *state, const char *hint);

bool kiss_scan_active(void) { return s_scr != NULL; }
void kiss_scan_set_bus(void *bus) { s_bus = bus; }

static void scan_teardown(void)
{
    if (s_tmr) { lv_timer_delete(s_tmr); s_tmr = NULL; }
#ifndef SIMULATOR
    camera_scan_stop();
    // The video wrote its rect straight into the framebuffer, past LVGL, so
    // LVGL believes that area is already painted. Without this, whatever
    // frame the camera left behind sits there until something else happens
    // to dirty it -- the black box the bench reported on the way out.
    lv_obj_invalidate(lv_screen_active());
#endif
    if (s_parser) { qrt_parser_free(s_parser); s_parser = NULL; }
    // camera_scan_stop() has ended the producer. Wipe before publishing the
    // slot as empty so no new decode can race with these stores.
    kiss_wipe(s_pend, sizeof s_pend);
    __atomic_store_n(&s_pend_len, 0, __ATOMIC_RELEASE);
    s_on_text = NULL;                  // raw mode never survives a teardown
    s_prog = NULL; s_hint = NULL;
}

void kiss_scan_close(void)   // idle auto-lock: no on_cancel (caller locks next)
{
    scan_teardown();
    kiss_wipe(s_psbt, sizeof s_psbt);
    if (s_scr) { lv_obj_delete_async(s_scr); s_scr = NULL; }
}

static void cancel_now(void)
{
    if (!s_scr) return;                // idempotent: two paths can reach here
    scan_teardown();
    kiss_wipe(s_psbt, sizeof s_psbt);
    lv_obj_delete_async(s_scr); s_scr = NULL;
    if (s_on_cancel) s_on_cancel();
}

// Second way out, for main.c. The close below is LVGL-routed, and on hardware
// the live camera bypasses LVGL entirely -- reported from a board where the
// top-left CLOSE did nothing and the only escape was pulling the power. The
// game's unlock gesture does NOT go through LVGL: game_tick reads the panel
// itself. This lets that known-working path reach the same cancel, without
// changing anything about the LVGL controls, which still work in the simulator.
void kiss_scan_cancel(void) { cancel_now(); }

// The visible control. Its own callback, so it does not repeat the corner
// hit-test below.
static void cancel_btn_cb(lv_event_t *e) { (void)e; cancel_now(); }

static void cancel_cb(lv_event_t *e)
{
    // Cancel ONLY from the top-left corner (the camera-close convention).
    // Tap-anywhere cancelled the scan every time the user's grip grazed the
    // glass — device testing found that out the hard way.
    //
    // The visible CANCEL lives on the bottom action row now; this corner
    // region stays live anyway because it costs nothing and it keeps working
    // for anyone who learned the camera close convention while the pill still
    // sat up here.
    //
    // Scaled with the canvas, like main.c's twin of this test. Unscaled on the
    // 3.5in the corner reached 30 px down into the live preview, so a tap on
    // the picture's top edge closed the scanner.
    lv_indev_t *indev = lv_event_get_indev(e);
    if (indev) {
        lv_point_t p;
        lv_indev_get_point(indev, &p);
        if (p.x >= SX(200) || p.y >= SY(110)) return;
    }
    cancel_now();
}

#ifndef SIMULATOR
// Vertical drag anywhere on the scan screen = preview zoom (same feel as the
// camera dev view). Zoom only changes the PREVIEW crop — the decoder always
// sees the full sensor.
static void zoom_drag_cb(lv_event_t *e)
{
    static int anchor = -1;
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) { anchor = -1; return; }
    if (c != LV_EVENT_PRESSING) return;
    lv_indev_t *indev = lv_event_get_indev(e);
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    if (anchor < 0) { anchor = p.y; return; }
    while (anchor - p.y >= 60) { camera_spike_zoom(+1); anchor -= 60; }
    while (p.y - anchor >= 60) { camera_spike_zoom(-1); anchor += 60; }
}
#endif

#ifndef SIMULATOR
// camera stream-task context: copy out and publish, nothing else
static void decode_cb(const char *data, size_t len)
{
    if (__atomic_load_n(&s_pend_len, __ATOMIC_ACQUIRE) || len == 0 ||
        len + 1 >= sizeof s_pend) return;
    memcpy(s_pend, data, len);
    s_pend[len] = 0;                 // defensive: parser is length-bounded anyway
    __atomic_store_n(&s_pend_len, len, __ATOMIC_RELEASE);   // publish LAST
}
#endif

static void feed(const char *data, size_t len)
{
    if (s_on_text) {                    // raw mode: first decode wins, verbatim
        if (len == 0) return;
        static char txt[sizeof s_pend];
        if (len >= sizeof txt) len = sizeof txt - 1;
        memcpy(txt, data, len);
        txt[len] = 0;
        void (*cb)(const char *, size_t) = s_on_text;
        s_on_text = NULL;
        scan_teardown();
        if (s_scr) { lv_obj_delete_async(s_scr); s_scr = NULL; }
        cb(txt, len);
        kiss_wipe(txt, sizeof txt);
        return;
    }
    if (!s_parser) return;
    int rc = qrt_parser_feed(s_parser, data, len);
    int seen = qrt_parser_seen(s_parser), total = qrt_parser_total(s_parser);
    // Too large to hold is a fact about THIS transfer, not a stray QR in
    // frame, and the difference is what the owner sees: an ignored code
    // leaves the counter sitting there forever with no explanation, which is
    // what a refused set used to look like. Say it, and drop the parts
    // already held so nothing is kept from a set that will never finish.
    // No hint: the way through is FROM SD CARD, and the action row under
    // this box already says so.
    if (rc == QRT_FEED_TOO_BIG) {
        SCAN_LOG("REFUSED: transfer larger than %u bytes", (unsigned)QRT_MAX_PSBT);
        qrt_parser_reset(s_parser);
        s_live = false;
        if (s_prog) scan_status(tr(STR_N_TOO_BIG), "");
        return;
    }
    // A final pMofN/UR fragment can be structurally valid while the completed
    // set fails base64 or its message checksum. Those decoders are terminal at
    // that point: retaining them and treating later frames as harmless extras
    // leaves the counter stuck forever. Drop the set and give the owner the
    // existing translated retry instruction.
    if (rc == QRT_FEED_CORRUPT) {
        SCAN_LOG("REFUSED: completed transfer failed checksum or encoding");
        qrt_parser_reset(s_parser);
        s_live = false;
        if (s_prog) scan_status(tr(STR_N_RETRY), "");
        return;
    }
    if (rc != 0) {                             // not a format this screen takes
        // THE ONE OUTCOME THE SCREEN NEVER REPORTED. A readable code that is
        // not a transaction was dropped in silence: an owner holding their
        // coordinator's RECEIVING address up to the sign scanner got "waiting
        // for QR" for as long as they cared to hold it, which is the same
        // screen as no code at all and the same screen as a dead camera. Three
        // states, one sentence.
        //
        // Only before a transfer has started. Mid-set the counter is the news,
        // and a stray code in frame may not displace it.
        if (s_prog && seen == 0 && !s_said_wrong) {
            s_live = false;
            scan_status(tr(STR_N_NOT_TX), "");
            s_said_wrong = true;
        }
#ifdef ESP_PLATFORM
        // Rate-limited: an unrecognised code sits in frame at ~10 decodes a
        // second and would otherwise bury every other line in the log.
        static uint32_t drops;
        if ((drops++ % 15) == 0) {
            char p[SCAN_PREFIX + 1];
            size_t n = len < SCAN_PREFIX ? len : SCAN_PREFIX;
            memcpy(p, data, n);
            p[n] = 0;
            for (size_t i = 0; i < n; i++)
                if (p[i] < 0x20 || p[i] > 0x7E) p[i] = '.';
            SCAN_LOG("IGNORED: decoded %u bytes, not a known PSBT QR format "
                     "(rc %d) starts \"%s\"", (unsigned)len, rc, p);
        }
#endif
        return;
    }
    SCAN_LOG("part accepted: %u bytes, %d of %d", (unsigned)len, seen, total);
    s_said_wrong = false;                  // a real transfer outranks the refusal
    s_live = false;                        // ...and the counter owns the line now
    if (s_prog) {
        char b[48];
        if (total > 1) snprintf(b, sizeof b, tr(STR_N_PARTS_FMT), seen, total);
        else snprintf(b, sizeof b, "%s", tr(STR_N_READING));
        scan_status(b, NULL);
    }
#ifndef SIMULATOR
    camera_scan_progress(seen, total);
#endif
    if (qrt_parser_complete(s_parser)) {
        size_t n = 0;
        int fmt = qrt_parser_format(s_parser);
        int rrc = qrt_parser_result(s_parser, s_psbt, sizeof s_psbt, &n);
        SCAN_LOG("complete: fmt %d, %u parts, %u bytes, rc %d",
                 fmt, (unsigned)total, (unsigned)n, rrc);
        if (rrc != 0) {
            // This used to back out of the scanner, which on screen is the
            // same thing as tapping cancel: the transfer reached 100% and the
            // scanner quit, saying nothing. Almost nothing gets this far now
            // -- every format refuses an oversized set at feed time -- but
            // what does gets the same sentence as the rest.
            SCAN_LOG("REJECTED after assembly: rc %d (over %u-byte cap?)",
                     rrc, (unsigned)sizeof s_psbt);
            kiss_wipe(s_psbt, sizeof s_psbt);
            qrt_parser_reset(s_parser);
            s_live = false;
            if (s_prog)
                scan_status(tr(rrc == QRT_FEED_TOO_BIG ? STR_N_TOO_BIG
                                                       : STR_N_RETRY), "");
            return;
        }
        scan_teardown();
        if (s_scr) { lv_obj_delete_async(s_scr); s_scr = NULL; }
        if (s_on_psbt) s_on_psbt(s_psbt, n, fmt);
        kiss_wipe(s_psbt, sizeof s_psbt);
    }
}

void kiss_scan_inject(const char *data, size_t len) { feed(data, len); }

// One poll's worth of the decoder's state, turned into the two lines.
static void scan_live(int osd, int fill)
{
    if (!s_live || !s_prog) return;
    const uint32_t now = lv_tick_get();
    if (osd == OSD_READ) return;               // feed() has the line from here
    if (osd == OSD_SEARCH) {
        const bool located = s_live_shown != OSD_SEARCH && s_live_shown != OSD_SEARCH + 8;
        if (located && now - s_seen_at < SCAN_LOST_MS)
            return;                            // a dropped pass, not a lost code
    } else {
        s_seen_at = now;
        s_search_from = now;
    }
    // 0..3 are the states; +8 is the searching line once its hint is due, +16
    // a located code that is small rather than dense.
    int show = osd;
    if (osd == OSD_SEARCH && now - s_search_from >= SCAN_HINT_MS) show += 8;
    if (osd == OSD_STUCK &&
        !(s_task == KISS_SCAN_TASK_PSBT && fill >= SCAN_FILL_DENSE)) show += 16;
    if (show == s_live_shown) return;
    s_live_shown = show;
    switch (show) {
    case OSD_SEARCH:      scan_status(tr(STR_N_WAIT_QR), ""); break;
    case OSD_SEARCH + 8:  scan_status(tr(STR_N_WAIT_QR), tr(STR_N_BIGGER)); break;
    case OSD_SEEN:        scan_status(tr(STR_C_OSD_SEEN_T), ""); break;
    case OSD_CUTOFF:      scan_status(tr(STR_C_OSD_CUTOFF_T), tr(STR_C_OSD_CUTOFF_S)); break;
    case OSD_STUCK:       scan_status(tr(STR_C_OSD_STUCK_T), tr(STR_C_OSD_STUCK_S)); break;
    case OSD_STUCK + 16:  scan_status(tr(STR_C_OSD_SEEN_T), tr(STR_N_BIGGER)); break;
    default: break;
    }
}

#ifdef SIMULATOR
// The decoder's state, set by the walk: there is no camera on the desktop, and
// these are sentences the gates have to measure on every board.
static int s_test_osd = OSD_SEARCH, s_test_fill;
void kiss_scan_test_state(int osd, int fill) { s_test_osd = osd; s_test_fill = fill; }
#endif

static void poll_cb(lv_timer_t *t)
{
    (void)t;
#ifndef SIMULATOR
    size_t n = __atomic_load_n(&s_pend_len, __ATOMIC_ACQUIRE);
    if (n) {
        static char tmp[sizeof s_pend];        // feed() may tear the timer down
        memcpy(tmp, s_pend, n);
        // Keep the slot marked occupied until its contents are gone.
        kiss_wipe(s_pend, sizeof s_pend);
        __atomic_store_n(&s_pend_len, 0, __ATOMIC_RELEASE);  // free the slot
        feed(tmp, n);
        kiss_wipe(tmp, sizeof tmp);
        return;
    }
    if (camera_spike_check_died() && s_prog) {
        s_live = false;
        scan_status(tr(STR_N_CAM_STOP), tr(STR_N_RETRY));
        lv_obj_invalidate(lv_screen_active()); // video gone: repaint the LVGL screen
        return;
    }
    {
        int fill = 0;
        const int osd = camera_scan_state(&fill);
        scan_live(osd, fill);
    }
#else
    scan_live(s_test_osd, s_test_fill);
#endif
}

static void scan_open_common(lv_obj_t *parent, kiss_scan_task_t task);


void kiss_scan_open(lv_obj_t *parent,
                      void (*on_psbt)(const uint8_t *, size_t, int),
                      void (*on_cancel)(void))
{
    if (s_scr) return;
    s_on_psbt = on_psbt;
    s_on_text = NULL;
    s_on_cancel = on_cancel;
    s_parser = qrt_parser_new();
    scan_open_common(parent, KISS_SCAN_TASK_PSBT);
}

void kiss_scan_open_raw(lv_obj_t *parent, kiss_scan_task_t task,
                          void (*on_text)(const char *, size_t),
                          void (*on_cancel)(void))
{
    if (s_scr) return;
    s_on_psbt = NULL;
    s_on_text = on_text;
    s_on_cancel = on_cancel;
    s_parser = NULL;                    // raw: no PSBT assembly
    scan_open_common(parent, task);
}

// ---- geometry ----
// The viewfinder keeps its column and its top edge; its SIZE has changed on the
// 4.3in since the camera was device tested here, and SCN_CAM_W carries the
// arithmetic. Everything around it is on the chrome contract now. The
// can/cannot cards that used to crowd the right column moved to the SIGN page's
// SCAN QR tab, where they can be read before the camera is even open -- what is
// left here is the picture, the one line that changes while you wait, and the
// way out.
#define SCN_CAM_X SX(48)
#if KISS_NARROW
// 6 lower on the 3.5in. The corner brackets are drawn 5 px outside the box,
// and at the scaled 74 their top arms sat 2 px under the header's hairline;
// at 80 they clear it by 8.
#define SCN_CAM_Y (SY(112) + 6)
#else
#define SCN_CAM_Y SY(112)
#endif
#if KISS_NARROW
#define SCN_CAM_W SX(300)
#else
// 273 SQUARE on the 4.3in, where this was 300x188, and the reason is the
// camera's MOUNTING rather than taste. The module sits a quarter turn to the
// landscape screen (camera_spike.c, the zoom ladder's note), so the sensor's
// 1288 px width is shown down the box's HEIGHT and its 728 px height across the
// box's WIDTH. orient_geometry then takes the widest crop that fills the box
// exactly at some N/16, and N is pinned from below by the width: the crop needs
// 16*W/N <= 728 rows, so a 300 wide box cannot go under 8/16 whatever its
// height, and 8/16 of a 188 tall box is the 376x600 crop it had -- 29% of the
// sensor's width, and a largest-square-subject of 376 px, half of what the
// sensor can give.
//
// A SQUARE box is what unlocks it, and 273 is the size that lands exactly on
// the sensor's short side: 16*273 = 4368 = 6 * 728, so N = 6 and the crop is
// 728x728 -- the full height of the frame and 56.5% of its width, centred. The
// largest square subject goes 376 -> 728 sensor px, all 728 of the short side,
// and square is the right shape to spend the room on because a QR is square and
// the reticle already is.
//
// It fits with the air the 3.5in keeps: bottom arms at 112 + 273 + 5 = 390,
// eight clear of the content floor at 398, and the right arms end at 326, well
// short of the text column at 396.
//
// Never taller than the room under it, since the box is square: the canvas of
// the 5in is 8/5 as wide and only 3/2 as tall, and the scaled 436 put the
// bottom arms 12 px into the action band. The arms are 5 px out and stop 3
// short of the band, which is the air the 7in's box has. The 4.3in and the
// 7in fit and keep their sizes.
#define SCN_CAM_W LV_MIN(SX(273), WT_CONTENT_BOTTOM - SCN_CAM_Y - 8)
#endif
#if KISS_NARROW
// 162 tall on the 3.5in, not the scaled 125, which on the glass read as a slot
// too small to aim through. The empty rows under the old box were the room:
// the bottom arms end at 80 + 162 + 5 = 247, the same air above the band's
// edge at 254 as the top arms keep under the hairline. The width stays at 180
// because with the sensor turned a quarter that is its whole 960 px side at
// 3/16, and 162 is exact at that scale, so the picture is 864x960 of the
// sensor (camera_spike.c, orient_geometry). A wider box would only magnify:
// past 180 the scale has to rise and the view gets narrower, and the column
// beside it gives up width its longest notes need.
#define SCN_CAM_H 162
#else
#define SCN_CAM_H SCN_CAM_W          // square: see SCN_CAM_W for why, and why 273
#endif

// The rect, for anything outside this file that has to put something in the
// same place. Below the #defines on purpose -- there is nowhere earlier it
// could read them from.
void kiss_scan_view_rect(int *x, int *y, int *w, int *h)
{
    if (x) *x = SCN_CAM_X;
    if (y) *y = SCN_CAM_Y;
    if (w) *w = SCN_CAM_W;
    if (h) *h = SCN_CAM_H;
}
#define SCN_COL_X SX(396)
#define SCN_COL_W SX(356)

// The face is picked per STRING, at every change. The status line wears half
// a dozen translated states (zu groß, démarrage caméra...) and the hint wears
// both a translated instruction and the camera driver's own text; a face
// chosen once from one of them drew the others in the ASCII-only mono set.
static void scan_line_set(lv_obj_t *l, const char *txt, int lines, bool big)
{
    const lv_font_t *f = big ? wt_chrome28(txt) : wt_chrome18(txt);
    // The status is ONE line, and it now wears sentences as well as states:
    // "Too much packed into this QR" is 28 characters where "waiting for QR"
    // is 14, and at the status rung it ended in dots on the 4.3in. It steps
    // down a rung at a time until the sentence fits its line. On the 3.5in's
    // 213 px column it does not fit at any rung, so there it takes a second
    // row at the floor rung, and scan_status moves the hint down under it.
    if (big) {
        const lv_font_t *const rung[] = { f, wt_chrome23(txt), wt_chrome21(txt),
                                          wt_chrome18(txt) };
        bool fits = false;
        for (size_t i = 0; i < sizeof rung / sizeof rung[0] && !fits; i++) {
            lv_point_t sz;
            f = rung[i];
            lv_text_get_size(&sz, txt, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            fits = sz.x <= SCN_COL_W;
        }
        lines = fits ? 1 : 2;
        lv_label_set_long_mode(l, fits ? LV_LABEL_LONG_DOT : LV_LABEL_LONG_WRAP);
    }
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_height(l, lines * lv_font_get_line_height(f));
    lv_label_set_text(l, txt);
}

#if KISS_NARROW
// The note under the status, placed after every change to the hint. On the
// 3.5in a long translation of it ran 20 px past the floor (de, ru) from its
// fixed row. It keeps that row while it fits and otherwise rises by what it
// overruns -- into the hint's rows while the hint is empty, and never above
// the lines a camera failure actually wrote there.
static lv_obj_t *s_note;
static void scan_note_place(void)
{
    if (!s_note || !s_hint) return;
    const char *ht = lv_label_get_text(s_hint);
    const bool empty = !ht || !*ht;
    // An empty hint holds no rows, so its box does not lie across the note.
    const lv_font_t *hf = lv_obj_get_style_text_font(s_hint, LV_PART_MAIN);
    const int hlh = lv_font_get_line_height(hf);
    int hint_h = 0;
    if (!empty) {
        lv_point_t hs;
        lv_text_get_size(&hs, ht, hf, 0, 0, SCN_COL_W, LV_TEXT_FLAG_NONE);
        hint_h = hs.y > 2 * hlh ? 2 * hlh : hs.y;
    }
    lv_obj_set_height(s_hint, empty ? 0 : 2 * hlh);
    lv_obj_update_layout(s_note);
    const int nh = lv_obj_get_height(s_note);
    // From where the hint IS: a two row status has moved it down.
    const int hy = lv_obj_get_style_y(s_hint, LV_PART_MAIN);
    const int top = empty ? hy : hy + hint_h + 6;
    int y = SY(232);
    if (y + nh > WT_CONTENT_BOTTOM) y = WT_CONTENT_BOTTOM - nh;
    if (y < top) y = top;
    lv_obj_set_y(s_note, y);
}
#endif

static void scan_status(const char *state, const char *hint)
{
    if (!s_prog || !s_hint) return;
    if (state) {
        scan_line_set(s_prog, state, 1, true);
        // The hint keeps its row unless the status took a second one.
        lv_obj_update_layout(s_prog);
        const int under = SY(124) + lv_obj_get_height(s_prog) + 4;
        lv_obj_set_y(s_hint, under > SY(168) ? under : SY(168));
    }
    if (hint)  scan_line_set(s_hint, hint, 2, false);
#if KISS_NARROW
    scan_note_place();
#endif
}

static void scan_open_common(lv_obj_t *parent, kiss_scan_task_t task)
{
    s_said_wrong = false;
    s_live = false;
    s_live_shown = -1;
    s_task = task;
    kiss_wipe(s_pend, sizeof s_pend);
    kiss_wipe(s_psbt, sizeof s_psbt);
    __atomic_store_n(&s_pend_len, 0, __ATOMIC_RELEASE);   // camera not started yet

    // The chrome contract: title and cursor, empty strip row, hairline, band.
    // The subtitle went with it -- "show the coordinator's QR to the camera"
    // restated what the viewfinder and the status line already say.
    s_scr = wt_chrome(parent, tr(STR_N_T));
    lv_obj_add_flag(s_scr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_scr, cancel_cb, LV_EVENT_CLICKED, NULL);
#ifndef SIMULATOR
    lv_obj_add_event_cb(s_scr, zoom_drag_cb, LV_EVENT_ALL, NULL);
#endif

    // The preview column. A PANEL, not an empty outline: before the first camera
    // frame lands (and always, in the simulator) this is the largest object on
    // the screen, and an unfilled rectangle that size reads as a hole rather than
    // as a viewport waiting for a picture.
    wt_viewfinder(s_scr, SCN_CAM_X, SCN_CAM_Y, SCN_CAM_W, SCN_CAM_H);

    // The right column: the one line that changes while you wait, at the size
    // the wait deserves, then the driver detail under it, then the sentence
    // that answers "can this rob me" -- de-boxed, on the glass, the way every
    // converted page carries its claims.
    s_prog = lv_label_create(s_scr);
    lv_obj_set_style_text_color(s_prog, INK_COL, 0);
    lv_obj_set_pos(s_prog, SCN_COL_X, SY(124));
    lv_obj_set_width(s_prog, SCN_COL_W);
    lv_label_set_long_mode(s_prog, LV_LABEL_LONG_DOT);
    scan_line_set(s_prog, tr(STR_N_STARTING), 1, true);

    // The camera-failure path writes the driver status here: technical
    // metadata, two lines, height pinned so the longest retry instruction
    // degrades inside its box instead of past the column's edge.
    s_hint = lv_label_create(s_scr);
    lv_obj_set_style_text_color(s_hint, MUT_COL, 0);
    lv_obj_set_pos(s_hint, SCN_COL_X, SY(168));
    lv_obj_set_width(s_hint, SCN_COL_W);
    lv_label_set_long_mode(s_hint, LV_LABEL_LONG_DOT);
    scan_line_set(s_hint, "", 2, false);

    // The sentence that answers "can this rob me", in the words of the door it
    // was opened by. The backup one is the note its own load screen already
    // carries beside SCAN, so the two say the same thing rather than two things.
    const int NOTE[] = {
        [KISS_SCAN_TASK_PSBT]   = STR_N_NOTHING_SIGNED,
        [KISS_SCAN_TASK_ADDR]   = STR_N_FOR_ADDR,
        [KISS_SCAN_TASK_BACKUP] = STR_W_LOAD_SCAN_NOTE,
        [KISS_SCAN_TASK_PASS]   = STR_N_FOR_PASS,
        [KISS_SCAN_TASK_MSG]    = STR_N_FOR_MSG,
    };
    const char *ntxt = tr(NOTE[task]);
    lv_obj_t *note = lv_label_create(s_scr);
    lv_label_set_text(note, ntxt);
    lv_obj_set_style_text_color(note, MUT_COL, 0);
    lv_obj_set_style_text_font(note, wt_chrome18(ntxt), 0);
    lv_obj_set_pos(note, SCN_COL_X, SY(232));
    lv_obj_set_width(note, SCN_COL_W);
    lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
#if KISS_NARROW
    s_note = note;
#endif

    scan_status(NULL, NULL);

    // CANCEL as the band's exit, and the SD alternative NAMED beside it: the
    // person struggling to scan does not know they have another option,
    // because that choice was a tab ago. Muted text, not a control, because
    // it is not reachable from here without cancelling first.
    wt_arrow_action(s_scr, tr(STR_C_CANCEL), true, false, SX(552), WT_ACTION_Y,
                    SX(200), true, cancel_btn_cb, NULL);
    // ...and only on the two doors a card can actually be used at. The address
    // checker has no card route and the passphrase has no file: naming one
    // there is an instruction that dead ends, printed under a live camera.
    if (task == KISS_SCAN_TASK_PSBT || task == KISS_SCAN_TASK_BACKUP) {
        const lv_font_t *of = wt_chrome18(tr(STR_N_OR_SD));
        lv_obj_t *or = lv_label_create(s_scr);
        lv_label_set_text(or, tr(STR_N_OR_SD));
        lv_obj_set_style_text_color(or, MUT_COL, 0);
        lv_obj_set_style_text_font(or, of, 0);
        lv_obj_set_pos(or, WT_ACT_X,
                       WT_ACTION_Y + (WT_ACTION_H - lv_font_get_line_height(of)) / 2);
        lv_obj_set_width(or, SX(480));
        lv_obj_set_height(or, lv_font_get_line_height(of));
        lv_label_set_long_mode(or, LV_LABEL_LONG_DOT);
    }

    s_tmr = lv_timer_create(poll_cb, 80, NULL);

#ifndef SIMULATOR
    camera_spike_set_preview_rect(SCN_CAM_X, SCN_CAM_Y, SCN_CAM_W, SCN_CAM_H);
    if (camera_scan_start(s_bus, decode_cb)) {
        scan_status(tr(STR_N_WAIT_QR), NULL);
        s_live = true;
    } else {
        scan_status(tr(STR_C_CAM_UNAVAIL), camera_spike_status());
    }
#else
    scan_status(tr(STR_N_WAIT_QR), NULL);
    s_live = true;
    s_test_osd = OSD_SEARCH;
    s_test_fill = 0;
#endif
    s_live_shown = OSD_SEARCH;
    s_seen_at = s_search_from = lv_tick_get();
}
