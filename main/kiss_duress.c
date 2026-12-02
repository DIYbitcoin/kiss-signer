// See kiss_duress.h. Two halves, both deliberately dependency-light:
//
//   * the stroke classifier -- pure integer geometry, no LVGL, so the desktop
//     test runner can hammer it with the shapes this panel actually sees
//   * the configuration -- NVS namespace "kiss" on device (the same namespace
//     as the other preferences), one RAM int on host builds
//
// The picker screens live in kiss_duress_ui.c so that this file stays
// linkable into /tmp/kisstest without dragging LVGL in behind it.
#include "kiss_duress.h"
#include "kiss_board.h"   // SX/SY: the floors are drawn on the wide canvas

#include <string.h>

// SHA-256 from the copy bundled with components/cUR, which the device, the
// host tests and the UI simulator all link; the simulator has no libwally.
#include "sha256/sha256.h"

#include "i18n_keys.h"
#include "kiss_wipe.h"

// ---- classifier ----------------------------------------------------------
//
// Everything is measured against the bounding box of the KISS that was just
// drawn, never against screen coordinates: people draw the word big or small,
// high or low, and a modifier is only meaningful relative to the word it
// modifies.
//
// The bands below do not tile the box. A flat stroke that is neither clearly
// high, clearly central nor clearly low returns WDG_NONE instead of being
// rounded to the nearest one. That is the whole safety argument of this file:
// refusing an ambiguous stroke costs a redraw, while guessing at one can put a
// passphrase keyboard on screen in front of somebody holding the device.

static int isqrt_i(long v)
{
    if (v <= 0) return 0;
    long x = v, y = (x + 1) / 2;
    while (y < x) { x = y; y = (x + v / x) / 2; }
    return (int)x;
}

static int dist_i(int ax, int ay, int bx, int by)
{
    long dx = bx - ax, dy = by - ay;
    return isqrt_i(dx * dx + dy * dy);
}

int kiss_duress_classify(const int *xs, const int *ys, int n,
                           int bx0, int by0, int bx1, int by1)
{
    if (!xs || !ys || n < 3)
        return WDG_NONE;

    const int W = bx1 - bx0, H = by1 - by0;
    if (W < SX(80) || H < SY(40))   // no usable reference frame; refuse
        return WDG_NONE;

    int sx0 = xs[0], sx1 = xs[0], sy0 = ys[0], sy1 = ys[0];
    long path = 0;
    for (int i = 1; i < n; i++) {
        if (xs[i] < sx0) sx0 = xs[i];
        if (xs[i] > sx1) sx1 = xs[i];
        if (ys[i] < sy0) sy0 = ys[i];
        if (ys[i] > sy1) sy1 = ys[i];
        path += dist_i(xs[i - 1], ys[i - 1], xs[i], ys[i]);
    }
    const int sw = sx1 - sx0, sh = sy1 - sy0;
    const int cy = (sy0 + sy1) / 2;
    const int span = sw > sh ? sw : sh;
    const int ends = dist_i(xs[0], ys[0], xs[n - 1], ys[n - 1]);

    // A loop AROUND the word: covers most of the box in both axes and finishes
    // near where it began. Checked first because a circle is wide and tall
    // enough to look like several other things if you only measure its box.
    //
    // The closing test is deliberately generous. It was ends*4 <= span, which
    // meant the bigger the loop the more precisely it had to close -- a board
    // reported having to draw the circle SMALL to get it to register, which is
    // the opposite of what a person does when circling a word. Hand-drawn loops
    // close worst when they are big and quick. Half the span, and a floor of
    // 60px so a small circle is not held to a few pixels either.
    int close = span / 2;
    if (close < SX(60)) close = SX(60);
    if (sw * 10 >= W * 6 && sh * 10 >= H * 6 && ends <= close)
        return WDG_CIRCLE;

    // Everything below is a single deliberate line, so the ink drawn must stay
    // close to the straight run between its ends. This is what stops the
    // three-sided remains of an abandoned circle from reading as a slash.
    const int straight = path * 100 <= 145L * ends;

    // Flat and at least half the width of the word -> underline / strike /
    // overline, told apart by where it sits. Note the gaps between the bands.
    if (straight && sw * 2 >= W && sh * 10 <= H * 3) {
        if (cy * 4 <= by0 * 4 + H)                      // top quarter, or above
            return WDG_OVERLINE;
        if (cy * 10 >= by0 * 10 + H * 3 &&              // middle 40%
            cy * 10 <= by0 * 10 + H * 7)
            return WDG_STRIKE;
        if (cy * 4 >= by0 * 4 + H * 3)                  // bottom quarter, or below
            return WDG_UNDERLINE;
        return WDG_NONE;                                // in a gap: do not guess
    }

    // One diagonal across the whole word, either direction.
    if (straight && sw * 2 >= W && sh * 2 >= H)
        return WDG_SLASH;

    // A tick: down-and-right to a vertex, then up-and-right well past it. The
    // vertex has to be interior -- a single stroke that only descends (the K's
    // lower arm) or only climbs (its upper arm) puts the lowest point at an end.
    if (sw * 5 >= W && sh * 5 >= H) {
        int vi = 0;
        for (int i = 1; i < n; i++)
            if (ys[i] > ys[vi]) vi = i;
        if (vi > 0 && vi < n - 1 &&
            xs[vi] > xs[0] && xs[n - 1] > xs[vi] &&
            (ys[vi] - ys[n - 1]) * 100 >= 35 * sh &&
            (ys[vi] - ys[0]) * 100 >= 20 * sh)
            return WDG_CHECK;
    }

    return WDG_NONE;
}

// ---- free marks -----------------------------------------------------------
//
// Same geometry, one thing removed: there is no word to measure against, so
// nothing here can ask "is this below it" or "is this half its width". Scale
// comes from an absolute floor instead. 80px on an 800x480 panel is a tenth of
// the screen -- big enough that a wobble, a tap or the tail of a swipe cannot
// reach it, small enough that a mark drawn casually still does.
//
// The tests are ordered exactly as the framed ones are, and for the same
// reason: a loop is wide and tall enough to look like several other things if
// you only measure its box, so it is asked first.
#define WDF_MIN_SPAN SX(80)

int kiss_duress_classify_free(const int *xs, const int *ys, int n)
{
    if (!xs || !ys || n < 3)
        return WDF_NONE;

    int sx0 = xs[0], sx1 = xs[0], sy0 = ys[0], sy1 = ys[0];
    long path = 0;
    for (int i = 1; i < n; i++) {
        if (xs[i] < sx0) sx0 = xs[i];
        if (xs[i] > sx1) sx1 = xs[i];
        if (ys[i] < sy0) sy0 = ys[i];
        if (ys[i] > sy1) sy1 = ys[i];
        path += dist_i(xs[i - 1], ys[i - 1], xs[i], ys[i]);
    }
    const int sw = sx1 - sx0, sh = sy1 - sy0;
    const int span = sw > sh ? sw : sh;      // the mark's own size...
    const int lo   = sw < sh ? sw : sh;      // ...and how square it is
    const int ends = dist_i(xs[0], ys[0], xs[n - 1], ys[n - 1]);

    if (span < WDF_MIN_SPAN)
        return WDF_NONE;                     // a wobble, not a mark

    // A loop: substantial on BOTH axes and finishing near where it began. The
    // closing rule is the generous one the framed circle already had to learn
    // -- hand-drawn loops close worst when they are big and quick, and asking
    // for precision is how a board ends up drawing tiny circles to be
    // understood at all.
    int close = span / 2;
    if (close < SX(60)) close = SX(60);
    if (lo * 10 >= span * 6 && ends <= close)
        return WDF_CIRCLE;

    // Everything below is one deliberate line, so the ink has to stay close to
    // the straight run between its ends. This is what stops the three-sided
    // remains of an abandoned loop from reading as a diagonal.
    const bool straight = path * 100 <= 145L * ends;

    // Flat: the ink stays inside 30% of its own width. A VERTICAL stroke is
    // deliberately not a fifth shape. It is the same gesture at 90 degrees, and
    // a hand that draws one quickly draws the other by accident; two shapes
    // that differ only by the angle of the wrist is how a sequence stops being
    // reproducible on a cold morning.
    if (straight && sh * 10 <= sw * 3)
        return WDF_LINE;

    // A diagonal spends itself on both axes.
    if (straight && lo * 2 >= span)
        return WDF_SLASH;

    // A tick: down-and-right to a vertex, then up-and-right well past it. The
    // vertex must be INTERIOR, which is the whole difference between a tick and
    // one descending stroke that happened to curve.
    if (lo * 5 >= span) {
        int vi = 0;
        for (int i = 1; i < n; i++)
            if (ys[i] > ys[vi]) vi = i;
        if (vi > 0 && vi < n - 1 &&
            xs[vi] > xs[0] && xs[n - 1] > xs[vi] &&
            (ys[vi] - ys[n - 1]) * 100 >= 35 * sh &&
            (ys[vi] - ys[0]) * 100 >= 20 * sh)
            return WDF_CHECK;
    }

    return WDF_NONE;
}

int kiss_duress_free_label_key(int mark)
{
    switch (mark) {
    // A free LINE reuses the strike label rather than the underline one: with
    // no word under it, "line through" is the name that does not promise a
    // position the mark no longer has.
    case WDF_LINE:   return STR_GD_STRIKE;
    case WDF_SLASH:  return STR_GD_SLASH;
    case WDF_CIRCLE: return STR_GD_CIRCLE;
    case WDF_CHECK:  return STR_GD_CHECK;
    default:         return -1;
    }
}

int kiss_duress_label_key(int gesture)
{
    switch (gesture) {
    case WDG_UNDERLINE: return STR_GD_UNDERLINE;
    case WDG_OVERLINE:  return STR_GD_OVERLINE;
    case WDG_STRIKE:    return STR_GD_STRIKE;
    case WDG_SLASH:     return STR_GD_SLASH;
    case WDG_CIRCLE:    return STR_GD_CIRCLE;
    case WDG_CHECK:     return STR_GD_CHECK;
    default:            return -1;
    }
}

// ---- unlock routing ------------------------------------------------------
// See kiss_duress.h for why this ignores the configured stroke, and why it
// lives here rather than beside the gesture plumbing in main.c.
//
// Outside the ESP_PLATFORM split below on purpose: there is one rule, and the
// device and the host must not be able to drift apart on it.
// The same rule, stated for a word made of FREE marks. `marked` is simply
// whether a mark followed the word.
//
// The mark is measured against the drawing's own bounding box, the way a mark
// after KISS is measured against KISS, so it carries a real WDG_* identity and
// the chosen swipe means the same thing whichever word comes before it. An
// owner who set a drawing and then a swipe used to find the swipe ignored:
// any mark at all opened the real keys.
static int route_swipe(bool word_ok, int stroke);

static int route_marked_swipe(bool word_ok, bool marked, int stroke)
{
    if (!word_ok)
        return WDR_NONE;
    if (!marked)
        return WDR_DECOY;
    // No swipe chosen: any mark reaches the passphrase, which is the way in a
    // drawing has always had, scribbles included. Routing those through the
    // classifier would send an owner who never opened the picker to the spare
    // the first time their mark is not one of the six shapes.
    if (kiss_duress_real() == WDG_NONE)
        return WDR_REAL;
    // Chosen: only theirs. A wrong shape or a scribble lands on the spare,
    // where no mark lands, so the two cannot be told apart from outside.
    return route_swipe(true, stroke);
}

static int route_swipe(bool word_ok, int stroke)
{
    if (!word_ok)
        return WDR_NONE;

    // The bare word ALWAYS opens the spare, on every device. This is the
    // property the uniform rule existed to protect and it is kept exactly: a
    // device that draws a passphrase keyboard for the obvious gesture has
    // announced that it has a passphrase, and no later screen can take that
    // back.
    if (stroke <= WDG_NONE || stroke >= WDG_N)
        return WDR_DECOY;

    // Nothing chosen: any stroke reaches the passphrase, which is the rule
    // every device shipped with. An owner who never opened the picker keeps
    // the way in they already have.
    const int want = kiss_duress_real();
    if (want == WDG_NONE)
        return WDR_REAL;

    // Chosen: only theirs. A wrong stroke lands on the spare, which is where
    // no stroke lands, so the two are indistinguishable from outside -- a
    // prober who tries one gets a plausible, working, funded signer five times
    // in six instead of the passphrase keyboard every time.
    //
    // This is the line whose absence made the picker theatre. It is also why
    // the picker can come back: it now decides something.
    //
    // No lockout, and that is a property of the escape hatch rather than of
    // this rule: the spare is a full session, its Settings reach WAYS IN, and
    // TURN THIS OFF clears the stroke from there (kiss_duress_ui.c ST_INTRO and
    // ST_NOPASS both offer it whenever one is set). Forgetting a stroke costs
    // an owner two taps inside the wallet they can always open, never their
    // keys.
    return (stroke == want) ? WDR_REAL : WDR_DECOY;
}

// ---- the YubiKey gate ------------------------------------------------------
//
// The one place the YubiKey decides anything, wrapped around both routers so
// no way in can skip it. Volatile: the YubiKey watch sets it on the card
// worker's core while the game reads it on the UI's.
static volatile bool s_key_seen;

void kiss_duress_key_seen(bool matched) { s_key_seen = matched; }
bool kiss_duress_key_present(void) { return s_key_seen; }

static int key_gate(int r)
{
    if (r == WDR_NONE)
        return r;                       // not a word: nothing to open
    switch (kiss_duress_key_mode()) {
    case WDK_OFF:
        return r;
    case WDK_ALONE:
        // The word is all that is drawn; the YubiKey is the difference. Any
        // swipe on top changes nothing, so the owner cannot get it wrong.
        return s_key_seen ? WDR_REAL : WDR_DECOY;
    default:
        // WDK_WITH_SWIPE, and any mode this build does not know, which can
        // only mean damage: the swipe AND the YubiKey, or the decoy.
        return (r == WDR_REAL && s_key_seen) ? WDR_REAL : WDR_DECOY;
    }
}

int kiss_duress_route(bool word_ok, int stroke)
{
    return key_gate(route_swipe(word_ok, stroke));
}

int kiss_duress_route_marked(bool word_ok, bool marked, int stroke)
{
    return key_gate(route_marked_swipe(word_ok, marked, stroke));
}

// ---- the YubiKey record ----------------------------------------------------

static void salted(const uint8_t salt[16], const uint8_t *msg, size_t len,
                   uint8_t out[32])
{
    uint8_t buf[16 + 128];
    if (len > sizeof buf - 16) len = sizeof buf - 16;   // an xpub is 111
    memcpy(buf, salt, 16);
    memcpy(buf + 16, msg, len);
    CRYAL_SHA256_CTX c;
    ur_bundled_sha256_init(&c);
    ur_bundled_sha256_update(&c, buf, 16 + len);
    ur_bundled_sha256_final(&c, out);
    kiss_wipe(&c, sizeof c);
    kiss_wipe(buf, sizeof buf);
}

static bool ct_eq32(const uint8_t a[32], const uint8_t b[32])
{
    uint8_t d = 0;
    for (int i = 0; i < 32; i++) d |= a[i] ^ b[i];
    return d == 0;
}

static bool valid_name(const char *name)
{
    if (!name) return false;
    size_t n = strnlen(name, WDK_NAME_MAX + 1);
    return n > 0 && n <= WDK_NAME_MAX;
}

int kiss_duress_key_make(kiss_duress_key_t *rec, const char *name,
                         const uint8_t chal[8], const uint8_t answer[32],
                         const char *xpub, void (*rng)(uint8_t *, size_t))
{
    if (!rec || !valid_name(name) || !chal || !answer || !xpub || !rng)
        return -1;
    size_t xl = strlen(xpub);
    if (xl == 0 || xl > 128)
        return -1;
    memset(rec, 0, sizeof *rec);
    memcpy(rec->chal, chal, sizeof rec->chal);
    rng(rec->salt, sizeof rec->salt);
    rng(rec->xsalt, sizeof rec->xsalt);
    salted(rec->salt, answer, 32, rec->answer_hash);
    salted(rec->xsalt, (const uint8_t *)xpub, xl, rec->xpub_hash);
    memcpy(rec->name, name, strlen(name));
    return 0;
}

bool kiss_duress_key_answer_ok(const kiss_duress_key_t *rec,
                               const uint8_t answer[32])
{
    if (!rec || !answer) return false;
    uint8_t h[32];
    salted(rec->salt, answer, 32, h);
    bool ok = ct_eq32(h, rec->answer_hash);
    kiss_wipe(h, sizeof h);
    return ok;
}

bool kiss_duress_key_xpub_ok(const kiss_duress_key_t *rec, const char *xpub)
{
    if (!rec || !xpub) return false;
    size_t xl = strlen(xpub);
    if (xl == 0 || xl > 128) return false;
    uint8_t h[32];
    salted(rec->xsalt, (const uint8_t *)xpub, xl, h);
    bool ok = ct_eq32(h, rec->xpub_hash);
    kiss_wipe(h, sizeof h);
    return ok;
}

// Stored as one blob, the mode byte first, so mode and record are written in
// the same commit and can never disagree. A record whose name is not a valid
// name is damage.
typedef struct {
    uint8_t mode;
    kiss_duress_key_t rec;
} key_blob_t;

static bool blob_ok(const key_blob_t *b)
{
    return b->mode > WDK_OFF && b->mode < WDK_N &&
           b->rec.name[WDK_NAME_MAX] == 0 && valid_name(b->rec.name);
}

// ---- configuration -------------------------------------------------------

static int valid_gesture(int g)
{
    return g == WDG_NONE || (g > WDG_NONE && g < WDG_N);   // WDG_NONE = off
}

// ---- the word ------------------------------------------------------------
//
// Validation and matching sit ABOVE the storage split, like kiss_duress_route
// does and for the same reason: there is one rule about what a word is, and the
// device and the host must not be able to drift apart on it.

static int valid_word(const uint8_t *marks, int n)
{
    if (n < 0 || n > WDW_MAX)
        return 0;
    for (int i = 0; i < n; i++)
        if (marks[i] <= WDF_NONE || marks[i] >= WDF_N)
            return 0;
    return 1;
}

int kiss_duress_word_len(void) { return kiss_duress_word_get(NULL); }

int kiss_duress_word_match(const uint8_t *marks, int n)
{
    uint8_t word[WDW_MAX];
    int wn = kiss_duress_word_get(word);
    // No word set is not a match against an empty prefix. It means KISS is
    // still the word and this function has no opinion; answering 0 sends the
    // caller to detect_cover_word, which is where that device belongs.
    if (wn <= 0 || !marks || n < wn)
        return 0;
    for (int i = 0; i < wn; i++)
        if (marks[i] != word[i])
            return 0;
    return wn;
}

#ifdef ESP_PLATFORM
#include "nvs.h"

// Deliberately NOT in kiss_seed.c's KEEP_KEYS: erasing the wallet must take
// the unlock configuration with it, or the next owner of a wiped device inherits
// a gesture layout for a seed that no longer exists.
#define K_REAL  "greal"

static int read_u8(const char *key)
{
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READONLY, &h) != ESP_OK)
        return WDG_NONE;
    uint8_t v = WDG_NONE;
    if (nvs_get_u8(h, key, &v) != ESP_OK)
        v = WDG_NONE;
    nvs_close(h);
    return v < WDG_N ? v : WDG_NONE;
}

int kiss_duress_real(void) { return read_u8(K_REAL); }

int kiss_duress_set(int gesture)
{
    if (!valid_gesture(gesture))
        return -1;
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK)
        return -1;
    int rc = nvs_set_u8(h, K_REAL, (uint8_t)gesture) == ESP_OK &&
             nvs_commit(h) == ESP_OK ? 0 : -1;
    nvs_close(h);
    return rc;
}

// The word: one blob, because the marks are only meaningful in order and a
// half-written word is worse than none. K_WORD absent = KISS.
#define K_WORD  "gword"

int kiss_duress_word_get(uint8_t out[WDW_MAX])
{
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READONLY, &h) != ESP_OK)
        return 0;
    uint8_t buf[WDW_MAX];
    size_t len = sizeof buf;
    int n = 0;
    if (nvs_get_blob(h, K_WORD, buf, &len) == ESP_OK && valid_word(buf, (int)len)) {
        n = (int)len;
        if (out) memcpy(out, buf, len);
    }
    nvs_close(h);
    return n;
}

int kiss_duress_word_set(const uint8_t *marks, int n)
{
    if (!valid_word(marks, n) || (n > 0 && !marks))
        return -1;
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK)
        return -1;
    esp_err_t e = n == 0 ? nvs_erase_key(h, K_WORD)
                         : nvs_set_blob(h, K_WORD, marks, (size_t)n);
    // Erasing a key that was never written is not a failure: it is the state
    // the caller asked for.
    if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
    int rc = (e == ESP_OK && nvs_commit(h) == ESP_OK) ? 0 : -1;
    nvs_close(h);
    return rc;
}

// The YubiKey record: one blob, so its mode and its record share a commit.
// Like K_REAL it is absent from KEEP_KEYS, so a wipe takes it.
#define K_KEY  "gkey"

static int key_blob_read(key_blob_t *b)
{
    memset(b, 0, sizeof *b);
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READONLY, &h) != ESP_OK)
        return 0;                       // no namespace yet: nothing set
    size_t len = sizeof *b;
    esp_err_t e = nvs_get_blob(h, K_KEY, b, &len);
    nvs_close(h);
    if (e == ESP_ERR_NVS_NOT_FOUND)
        return 0;
    if (e != ESP_OK || len != sizeof *b || !blob_ok(b)) {
        // Something is stored and it is not a record this build can read.
        // That is damage, never "off": it fails closed, to the decoy.
        memset(b, 0, sizeof *b);
        b->mode = WDK_WITH_SWIPE;
        return -1;
    }
    return 0;
}

int kiss_duress_key_mode(void)
{
    key_blob_t b;
    (void)key_blob_read(&b);
    int m = b.mode;
    kiss_wipe(&b, sizeof b);
    return m;
}

int kiss_duress_key_get(kiss_duress_key_t *out)
{
    key_blob_t b;
    int rc = key_blob_read(&b);
    if (rc == 0 && b.mode != WDK_OFF && out)
        *out = b.rec;
    rc = (rc == 0 && b.mode != WDK_OFF) ? 0 : -1;
    kiss_wipe(&b, sizeof b);
    return rc;
}

int kiss_duress_key_set(int mode, const kiss_duress_key_t *rec)
{
    if (mode < WDK_OFF || mode >= WDK_N)
        return -1;
    key_blob_t b;
    memset(&b, 0, sizeof b);
    if (mode != WDK_OFF) {
        if (!rec)
            return -1;
        b.mode = (uint8_t)mode;
        b.rec = *rec;
        if (!blob_ok(&b)) {
            kiss_wipe(&b, sizeof b);
            return -1;
        }
    }
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK) {
        kiss_wipe(&b, sizeof b);
        return -1;
    }
    esp_err_t e = mode == WDK_OFF ? nvs_erase_key(h, K_KEY)
                                  : nvs_set_blob(h, K_KEY, &b, sizeof b);
    if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
    int rc = (e == ESP_OK && nvs_commit(h) == ESP_OK) ? 0 : -1;
    nvs_close(h);
    kiss_wipe(&b, sizeof b);
    return rc;
}

// The word and the YubiKey go with the gesture, and for the same reason: a
// wiped device must not answer to the previous owner's way in.
void kiss_duress_forget(void)
{
    (void)kiss_duress_set(WDG_NONE);
    (void)kiss_duress_word_set(NULL, 0);
    (void)kiss_duress_key_set(WDK_OFF, NULL);
    s_key_seen = false;
}

#else   // host (sim + desktop tests)

static int s_real = WDG_NONE;

int kiss_duress_real(void) { return s_real; }

int kiss_duress_set(int gesture)
{
    if (!valid_gesture(gesture))
        return -1;
    s_real = gesture;
    return 0;
}

static uint8_t s_word[WDW_MAX];
static int     s_word_n;

int kiss_duress_word_get(uint8_t out[WDW_MAX])
{
    if (out && s_word_n > 0) memcpy(out, s_word, (size_t)s_word_n);
    return s_word_n;
}

int kiss_duress_word_set(const uint8_t *marks, int n)
{
    if (!valid_word(marks, n) || (n > 0 && !marks))
        return -1;
    if (n > 0) memcpy(s_word, marks, (size_t)n);
    s_word_n = n;
    return 0;
}

static key_blob_t s_key;
static bool s_key_damaged;      // test seam: a stored record that will not read

void kiss_duress_key_sim_damage(void) { s_key_damaged = true; }

int kiss_duress_key_mode(void)
{
    return s_key_damaged ? WDK_WITH_SWIPE : s_key.mode;
}

int kiss_duress_key_get(kiss_duress_key_t *out)
{
    if (s_key_damaged || s_key.mode == WDK_OFF)
        return -1;
    if (out) *out = s_key.rec;
    return 0;
}

int kiss_duress_key_set(int mode, const kiss_duress_key_t *rec)
{
    if (mode < WDK_OFF || mode >= WDK_N)
        return -1;
    key_blob_t b;
    memset(&b, 0, sizeof b);
    if (mode != WDK_OFF) {
        if (!rec)
            return -1;
        b.mode = (uint8_t)mode;
        b.rec = *rec;
        if (!blob_ok(&b))
            return -1;
    }
    s_key = b;
    s_key_damaged = false;
    return 0;
}

void kiss_duress_forget(void)
{
    s_real = WDG_NONE;
    s_word_n = 0;
    memset(&s_key, 0, sizeof s_key);
    s_key_damaged = false;
    s_key_seen = false;
}

#endif
