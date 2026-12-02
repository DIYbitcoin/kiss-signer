// See kiss_coverword.h for why this is not in main.c any more.
#include "kiss_coverword.h"
#include "kiss_board.h"   // SX/SY: the floors are drawn on the wide canvas
#include "kiss_gword.h"   // GW_MAX_STROKES: the most a word can keep

// Recognise a "K": a left vertical spine, and anything reaching to the right.
// Deliberately LENIENT -- this is cover, not the lock. A plain tap or a flat
// swipe still will not match, which is all it has to refuse.
static bool cw_is_k(const int *xs, const int *ys, int n)
{
    if (n < 8) return false;
    int minx = xs[0], maxx = xs[0], miny = ys[0], maxy = ys[0];
    for (int i = 1; i < n; i++) {
        if (xs[i] < minx) minx = xs[i];
        if (xs[i] > maxx) maxx = xs[i];
        if (ys[i] < miny) miny = ys[i];
        if (ys[i] > maxy) maxy = ys[i];
    }
    int w = maxx - minx, h = maxy - miny;
    if (w < SX(40) || h < SY(50)) return false;   // needs a bit of size, easy to meet
    int spine_top = 0, spine_bot = 0;
    bool arm = false;
    // Integer comparisons against the bbox rather than float normalisation:
    // same decision, no libm, and it rounds identically on the device and on
    // the desktop runner. nx < 0.50 becomes 2*(x-minx) < w, and so on.
    for (int i = 0; i < n; i++) {
        int dx = xs[i] - minx, dy = ys[i] - miny;
        if (2 * dx < w) { if (2 * dy < h) spine_top++; else spine_bot++; }
        if (20 * dx > 9 * w) arm = true;     // nx > 0.45
    }
    return spine_top >= 1 && spine_bot >= 1 && arm;
}

// A K with both arms: cw_is_k, and ink right of the spine in the upper half
// AND in the lower half. Stricter on purpose: it refuses the owner's word, so
// an L, whose only reach right is its foot, must not read as a K begun.
static bool cw_is_k_armed(const int *xs, const int *ys, int n)
{
    if (!cw_is_k(xs, ys, n)) return false;
    int minx = xs[0], maxx = xs[0], miny = ys[0], maxy = ys[0];
    for (int i = 1; i < n; i++) {
        if (xs[i] < minx) minx = xs[i];
        if (xs[i] > maxx) maxx = xs[i];
        if (ys[i] < miny) miny = ys[i];
        if (ys[i] > maxy) maxy = ys[i];
    }
    const int w = maxx - minx, h = maxy - miny;
    bool up = false, down = false;
    for (int i = 0; i < n; i++) {
        if (20 * (xs[i] - minx) <= 9 * w) continue;      // not right of the spine
        if (2 * (ys[i] - miny) < h) up = true; else down = true;
    }
    return up && down;
}

bool cw_match(const int *xs, const int *ys, const uint8_t *sid,
                int n, int strokes)
{
    if (!xs || !ys || !sid) return false;
    // Deliberateness comes from PEN LIFTS, not x-gaps: writing K I S S means at
    // least four separate strokes (K may take two or three). Stroke count is
    // immune to fat-finger blur, so it can be strict where the x-clustering
    // below stays forgiving -- one wide stroke or a casual zigzag never fires.
    if (strokes < 4) return false;
    if (n < 10) return false;
    if (n > CW_MAX_PTS) n = CW_MAX_PTS;

    int minx = xs[0], maxx = xs[0], miny = ys[0], maxy = ys[0];
    for (int i = 1; i < n; i++) {
        if (xs[i] < minx) minx = xs[i];
        if (xs[i] > maxx) maxx = xs[i];
        if (ys[i] < miny) miny = ys[i];
        if (ys[i] > maxy) maxy = ys[i];
    }
    int w = maxx - minx, h = maxy - miny;
    // LOOSENED, and the reason is worth writing down: this used to be the gate
    // in front of the passphrase keyboard, so a false positive was a tell and
    // strictness was cheap. It now opens the DECOY, so a fumbled shape costs
    // nothing at all -- someone lands in a spare wallet.
    if (w < SX(120) || h < SY(35)) return false;   // still a word, just a smaller one
    if (w < h) return false;                 // wider than tall

    // Letter clusters along x. Letters are continuous in x; a 1-bin empty gap
    // marks a letter break. Bins are filled along same-stroke segments (not
    // just at touch samples): a fast stroke leaves >1-bin gaps between samples,
    // which used to split one letter into two phantom clusters.
    enum { KB = 40 };
    bool occ[KB];
    for (int b = 0; b < KB; b++) occ[b] = false;
    for (int i = 0; i < n; i++) {
        int b1 = (xs[i] - minx) * KB / (w + 1);
        occ[b1] = true;
        if (i > 0 && sid[i] == sid[i - 1]) {
            int b0 = (xs[i - 1] - minx) * KB / (w + 1);
            for (int b = b0 < b1 ? b0 : b1; b <= (b0 < b1 ? b1 : b0); b++)
                occ[b] = true;
        }
    }
    int clusters = 0, gap = 0, k_hi = 0;
    bool in = false;
    for (int b = 0; b < KB; b++) {
        if (occ[b]) {
            if (!in) { clusters++; in = true; }
            if (clusters == 1) k_hi = b;     // right edge of the leftmost letter
            gap = 0;
        } else if (in && ++gap >= 1) {
            in = false;
        }
    }
    int kcut = minx + (k_hi + 1) * (w + 1) / KB;   // isolate the leftmost letter

    // THE FIX. Clusters alone cannot tell KISS from KIS: a finger-drawn "SS"
    // usually merges into one blob in x, so this was loosened to 3 -- and 3 is
    // exactly what KIS produces. The comment here claimed four clusters were
    // required and the code asked for three, for months.
    //
    // The stroke count could not supply the missing strictness either, whatever
    // the old comment said: a K costs two or three lifts by this file's own
    // admission, so K+I+S already clears strokes >= 4.
    //
    // So count the letters AFTER the K by pen lift, which x-blur cannot touch.
    // KISS has three of them (I, S, S) however badly the S's merge; KIS has
    // two. Stroke ids are monotone within a draw, so one pass counts each
    // stroke once even though an S loops back and forth across the cut.
    int right_strokes = 0, last = -1;
    for (int i = 0; i < n; i++) {
        if (xs[i] <= kcut) continue;
        if ((int)sid[i] != last) { right_strokes++; last = (int)sid[i]; }
    }
    // Either reading is enough, because the two blur in opposite directions:
    // the S's merging costs a cluster and leaves the lifts intact, while the K
    // and I merging costs a right-hand lift and leaves the clusters intact.
    // Demanding both would refuse ordinary handwriting; demanding neither is
    // what let KIS through.
    if (clusters < 4 && right_strokes < 3) return false;

    // ...and the leftmost letter must be a (lenient) K.
    int lx[CW_MAX_PTS], ly[CW_MAX_PTS];
    int ln = 0;
    for (int i = 0; i < n && ln < CW_MAX_PTS; i++)
        if (xs[i] <= kcut) { lx[ln] = xs[i]; ly[ln] = ys[i]; ln++; }
    return cw_is_k(lx, ly, ln);
}

// ---- the two tap way in ----------------------------------------------------
//
// One tick, and it is the FIRST tap's. Nothing here knows about the network:
// main.c holds that condition, so this stays a pure pair detector the desktop
// runner can hammer with taps and clocks.
static uint32_t cw_qt_t;
static bool     cw_qt_armed;

bool cw_quick_zone(int x, int y)
{
    return x >= 0 && y >= 0 && x < CW_QT_BOX && y < CW_QT_BOX;
}

void cw_quick_reset(void) { cw_qt_armed = false; }

bool cw_quick_tap(int x, int y, uint32_t now_ms)
{
    if (!cw_quick_zone(x, y)) { cw_qt_armed = false; return false; }
    // Unsigned subtraction, so the ~49 day tick wrap is not a way in and not a
    // way out either.
    if (cw_qt_armed && (uint32_t)(now_ms - cw_qt_t) <= CW_QT_MS) {
        cw_qt_armed = false;
        return true;
    }
    cw_qt_armed = true;
    cw_qt_t = now_ms;
    return false;
}

// ---- the owner's word against KISS ----------------------------------------

// The run of points whose stroke is the a-th to the b-th (0 based, by order
// of appearance), copied into out. Returns the count.
static int cw_strokes(const int *xs, const int *ys, const uint8_t *sid, int n,
                      int a, int b, int *ox, int *oy, uint8_t *osid)
{
    int k = -1, m = 0;
    for (int i = 0; i < n && m < CW_MAX_PTS; i++) {
        if (i == 0 || sid[i] != sid[i - 1]) k++;
        if (k < a) continue;
        if (k > b) break;
        ox[m] = xs[i]; oy[m] = ys[i]; osid[m] = sid[i]; m++;
    }
    return m;
}

static int cw_count_strokes(const uint8_t *sid, int n)
{
    int s = 0;
    for (int i = 0; i < n; i++)
        if (i == 0 || sid[i] != sid[i - 1]) s++;
    return s;
}

static int t_x[CW_MAX_PTS], t_y[CW_MAX_PTS];
static uint8_t t_sid[CW_MAX_PTS];

bool cw_match_tail(const int *xs, const int *ys, const uint8_t *sid, int n)
{
    if (!xs || !ys || !sid || n <= 0) return false;
    if (n > CW_MAX_PTS) n = CW_MAX_PTS;
    int s = cw_count_strokes(sid, n);
    for (int a = 0; a + 4 <= s; a++) {     // KISS takes four strokes at least
        int m = cw_strokes(xs, ys, sid, n, a, s - 1, t_x, t_y, t_sid);
        if (cw_match(t_x, t_y, t_sid, m, s - a))
            return true;
    }
    return false;
}

bool cw_could_start_kiss(const int *xs, const int *ys, const uint8_t *sid,
                         int n)
{
    if (!xs || !ys || !sid || n < 8) return false;
    if (n > CW_MAX_PTS) n = CW_MAX_PTS;
    int minx = xs[0], maxx = xs[0];
    for (int i = 1; i < n; i++) {
        if (xs[i] < minx) minx = xs[i];
        if (xs[i] > maxx) maxx = xs[i];
    }
    int w = maxx - minx;
    // Letters by the same column test cw_match uses: ink in a column of the
    // drawing's width, joined along each stroke.
    enum { KB = 40 };
    bool occ[KB];
    for (int b = 0; b < KB; b++) occ[b] = false;
    for (int i = 0; i < n; i++) {
        int b1 = (xs[i] - minx) * KB / (w + 1);
        occ[b1] = true;
        if (i > 0 && sid[i] == sid[i - 1]) {
            int b0 = (xs[i - 1] - minx) * KB / (w + 1);
            for (int b = b0 < b1 ? b0 : b1; b <= (b0 < b1 ? b1 : b0); b++)
                occ[b] = true;
        }
    }
    int clusters = 0, k_hi = 0;
    bool in = false;
    for (int b = 0; b < KB; b++) {
        if (occ[b]) {
            if (!in) { clusters++; in = true; }
            if (clusters == 1) k_hi = b;
        } else {
            in = false;
        }
    }
    if (clusters > 3) return false;
    int kcut = minx + (k_hi + 1) * (w + 1) / KB;
    int m = 0;
    for (int i = 0; i < n && m < CW_MAX_PTS; i++)
        if (xs[i] <= kcut) { t_x[m] = xs[i]; t_y[m] = ys[i]; m++; }
    return cw_is_k_armed(t_x, t_y, m);
}

// The width KISS is drawn at on the cover, on the wide canvas.
#define CW_COVER_W SX(420)

int cw_word_refusal(const int *xs, const int *ys, const uint8_t *sid, int n)
{
    static int sx[CW_MAX_PTS], sy[CW_MAX_PTS];
    if (!xs || !ys || !sid || n <= 0) return CW_WORD_OK;
    if (n > CW_MAX_PTS) n = CW_MAX_PTS;
    int s = cw_count_strokes(sid, n);
    if (s > GW_MAX_STROKES)
        return CW_WORD_TOO_LONG;

    // The first stroke, as the cover's tap test sees it.
    int x0 = xs[0], x1 = xs[0], y0 = ys[0], y1 = ys[0];
    for (int i = 1; i < n && sid[i] == sid[0]; i++) {
        if (xs[i] < x0) x0 = xs[i];
        if (xs[i] > x1) x1 = xs[i];
        if (ys[i] < y0) y0 = ys[i];
        if (ys[i] > y1) y1 = ys[i];
    }
    if (x1 - x0 < CW_TAP_BOX && y1 - y0 < CW_TAP_BOX)
        return CW_WORD_TAP;

    // At cover size: the KISS reader has size floors, and a word written small
    // here can be drawn large there.
    int minx = xs[0], maxx = xs[0], miny = ys[0];
    for (int i = 1; i < n; i++) {
        if (xs[i] < minx) minx = xs[i];
        if (xs[i] > maxx) maxx = xs[i];
        if (ys[i] < miny) miny = ys[i];
    }
    int w = maxx - minx;
    long num = w < CW_COVER_W && w > 0 ? CW_COVER_W : 1;
    long den = w < CW_COVER_W && w > 0 ? w : 1;
    for (int i = 0; i < n; i++) {
        sx[i] = minx + (int)((xs[i] - minx) * num / den);
        sy[i] = miny + (int)((ys[i] - miny) * num / den);
    }

    // Any run of its strokes: a word that holds KISS anywhere would open the
    // decoy partway through, or KISS would open the real signer.
    for (int a = 0; a < s; a++)
        for (int b = a + 3; b < s; b++) {
            int m = cw_strokes(sx, sy, sid, n, a, b, t_x, t_y, t_sid);
            if (cw_match(t_x, t_y, t_sid, m, b - a + 1))
                return CW_WORD_KISS;
        }
    // The whole word as the first letters of KISS: someone drawing KISS who
    // pauses after those letters would have drawn the word, and the cover
    // would ask for the passphrase in front of them.
    if (cw_could_start_kiss(sx, sy, sid, n))
        return CW_WORD_KISS_START;
    return CW_WORD_OK;
}

int cw_word_check(const int *xs, const int *ys, const uint8_t *sid, int n,
                  gw_template_t *out)
{
    const int why = cw_word_refusal(xs, ys, sid, n);
    if (why != CW_WORD_OK) return why;
    if (gw_make(xs, ys, sid, n, out) != 0) return CW_WORD_SMALL;
    if (gw_is_kiss_start(out)) return CW_WORD_KISS_START;
    return CW_WORD_OK;
}
