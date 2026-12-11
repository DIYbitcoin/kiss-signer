// Host tests for the camera entropy scoring: the two gates a frame has to
// clear, the credit it earns, and the fold into the chain (main/kiss_cament.c).
// Build: sim/build_test.sh -> /tmp/kisstest
//
// A frame here is plain memory, so every case a holder can put in front of the
// lens has a picture that stands for it: a covered lens is one value, a frozen
// view is the same frame again, a live view is a new frame each time.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wally_core.h"
#include "wally_crypto.h"
#include "kiss_crypto.h"
#include "kiss_cament.h"

static int fails;

static void ok(const char *name, int cond)
{
    if (cond) { printf("PASS: %s\n", name); }
    else      { printf("FAIL: %s\n", name); fails++; }
}

static uint32_t s_hist[KISS_CAMENT_HIST_BINS];

// The frames are a plain LCG so the Python below can draw the same ones.
static uint32_t s_lcg;
static void noise(uint16_t *px, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        s_lcg = s_lcg * 1664525u + 1013904223u;
        px[i] = (uint16_t)(s_lcg >> 16);
    }
}

#define STRIDE  KISS_CAMENT_SUB_STRIDE
#define SMALL_K 64                      // samples in a small frame
#define SMALL_N ((size_t)STRIDE * SMALL_K)
#define BIG_K   800                     // 1 sample is 0.125 percent
#define BIG_N   ((size_t)STRIDE * BIG_K)

static uint16_t s_a[BIG_N], s_b[BIG_N];

static void hex32(const uint8_t h[32], char out[65])
{
    for (int i = 0; i < 32; i++) snprintf(out + i * 2, 3, "%02x", h[i]);
}

// The chain after one baseline frame and ten credited ones, 64 samples each,
// LCG seeded 12345. Independently computed, gates and all left out: just
// sha256 of each frame's every 227th pixel, folded as sha256(chain || digest),
// skipping the first frame.
//   python3 - <<'PY'
//   import hashlib, struct
//   x = 12345
//   def frame(n):
//       global x
//       out = []
//       for _ in range(n):
//           x = (x * 1664525 + 1013904223) & 0xffffffff
//           out.append(x >> 16)
//       return out
//   chain = bytes(32)
//   for f in range(11):
//       sub = frame(227 * 64)[0::227]
//       if f:
//           d = hashlib.sha256(struct.pack('<64H', *sub)).digest()
//           chain = hashlib.sha256(chain + d).digest()
//   print(chain.hex())
//   PY
static const char *LIVE_CHAIN =
    "4699c81a0b2cb7211219628f5cc43dc975a8cd1b2e24a7ec9f060781d7770193";
// The same, one frame further: range(12) in the Python above.
static const char *LIVE_CHAIN_12 =
    "ffa8bfe95cc71eca726188be37faa092d8f60bdc0d4846793f8ba115bde0f66d";

// One frame the way the camera task hands it over while a session is open:
// the reading, then the gates and the fold.
static int frame(const uint16_t *px, size_t n)
{
    kiss_cament_read(px, n, s_hist);
    return kiss_cament_fold(px, n);
}

// `values` colours in equal shares, as stripes one pixel wide, moved along by
// `shift` pixels. Green runs 0, 4, 8... so two neighbours are four steps apart.
static void stripes(uint16_t *px, size_t n, int values, int shift)
{
    for (size_t i = 0; i < n; i++)
        px[i] = (uint16_t)((((i + (size_t)shift) % (size_t)values) * 4u) << 5);
}

// A covered lens, and a wall with nothing on it: one value, zero bits.
static void test_covered_lens(void)
{
    uint8_t out[32];
    int earned = 0;
    kiss_cament_reset();
    ok("a new session opens on DARK", kiss_cament_reason() == KISS_CAMENT_DARK);
    memset(s_a, 0, sizeof s_a);
    for (int i = 0; i < 300; i++) earned += frame(s_a, BIG_N);
    ok("covered lens: 300 frames earn nothing", earned == 0);
    ok("covered lens: the bar stays empty", kiss_cament_accum() == 0);
    ok("covered lens: the reading is zero bits", kiss_cament_meter() == 0);
    ok("covered lens: the reason is DARK", kiss_cament_reason() == KISS_CAMENT_DARK);
    ok("covered lens: no chain is handed out", kiss_cament_take(out) != 0);

    kiss_cament_reset();
    for (size_t i = 0; i < BIG_N; i++) s_a[i] = 0x8410;
    earned = 0;
    for (int i = 0; i < 300; i++) earned += frame(s_a, BIG_N);
    ok("flat lit wall: 300 frames earn nothing", earned == 0);
    ok("flat lit wall: the reason is DARK", kiss_cament_reason() == KISS_CAMENT_DARK);
}

// A printed photo under a propped device: all the detail there is, and the
// same frame every time.
static void test_frozen_view(void)
{
    uint8_t out[32];
    int earned = 0;
    kiss_cament_reset();
    s_lcg = 777;
    noise(s_a, BIG_N);
    for (int i = 0; i < 300; i++) earned += frame(s_a, BIG_N);
    ok("frozen view: the reading is high", kiss_cament_meter() >= 120);
    ok("frozen view: 300 frames earn nothing", earned == 0);
    ok("frozen view: the bar stays empty", kiss_cament_accum() == 0);
    ok("frozen view: the reason is STILL", kiss_cament_reason() == KISS_CAMENT_STILL);
    ok("frozen view: no chain is handed out", kiss_cament_take(out) != 0);
}

// A live view: the first frame is only a baseline, each one after it earns
// the cap, and the tenth of those fills the bar.
static void test_live_view(void)
{
    uint8_t out[32];
    char hex[65];
    kiss_cament_reset();
    s_lcg = 12345;
    noise(s_a, SMALL_N);
    ok("live view: the first frame earns nothing", frame(s_a, SMALL_N) == 0);
    ok("live view: and leaves the opening reason", kiss_cament_reason() == KISS_CAMENT_DARK);
    int each = 1;
    for (int i = 0; i < 9; i++) {
        noise(s_a, SMALL_N);
        if (frame(s_a, SMALL_N) != KISS_CAMENT_FRAME_CAP) each = 0;
    }
    ok("live view: a frame earns the cap and no more", each);
    ok("live view: the reason is OK", kiss_cament_reason() == KISS_CAMENT_OK);
    ok("live view: nine credited frames are not full", kiss_cament_accum() == 1080);
    memset(out, 0xA5, sizeof out);
    ok("live view: one frame short hands out nothing", kiss_cament_take(out) != 0);
    int untouched = 1;
    for (size_t i = 0; i < sizeof out; i++) if (out[i] != 0xA5) untouched = 0;
    ok("live view: and leaves the caller's buffer alone", untouched);
    noise(s_a, SMALL_N);
    ok("live view: the tenth frame is credited", frame(s_a, SMALL_N) == KISS_CAMENT_FRAME_CAP);
    ok("live view: the bar is full", kiss_cament_accum() == KISS_CAMENT_TARGET_X10);
    ok("live view: a full bar hands out the chain", kiss_cament_take(out) == 0);
    hex32(out, hex);
    ok("live view: the chain is the folded frames", strcmp(hex, LIVE_CHAIN) == 0);

    noise(s_a, SMALL_N);
    ok("live view: a full bar is not credited again", frame(s_a, SMALL_N) == 0);
    ok("live view: and does not grow", kiss_cament_accum() == KISS_CAMENT_TARGET_X10);
    // The holder has not tapped yet, so the session is still open: a frame
    // that earns something keeps going into the chain, bar full or not.
    ok("live view: the full bar still hands out a chain", kiss_cament_take(out) == 0);
    hex32(out, hex);
    ok("live view: a full bar keeps folding", strcmp(hex, LIVE_CHAIN_12) == 0);
    uint8_t again[32];
    ok("live view: taking does not use the chain up",
       kiss_cament_take(again) == 0 && memcmp(out, again, 32) == 0);
    ok("live view: a full bar still refuses a NULL buffer", kiss_cament_take(NULL) != 0);
    ok("live view: a refused NULL leaves the chain alone",
       kiss_cament_take(again) == 0 && memcmp(out, again, 32) == 0);

    // Still open, bar full: the last frame again is a frozen view and a zeroed
    // one is a covered lens. Neither earns, so neither is folded, full or not.
    ok("live view: after the bar fills a repeat earns nothing", frame(s_a, SMALL_N) == 0);
    ok("live view: after the bar fills a repeat reads STILL",
       kiss_cament_reason() == KISS_CAMENT_STILL);
    memset(s_b, 0, SMALL_N * sizeof s_b[0]);
    ok("live view: after the bar fills a covered frame earns nothing", frame(s_b, SMALL_N) == 0);
    ok("live view: after the bar fills a covered frame reads DARK",
       kiss_cament_reason() == KISS_CAMENT_DARK);
    ok("live view: after the bar fills, unearned frames still stay out",
       kiss_cament_take(again) == 0 && memcmp(out, again, 32) == 0);
}

// What the chain should be after one more frame, worked out here from the
// frame alone: every STRIDE'th pixel, hashed, folded as sha256(chain || digest).
static void fold_want(uint8_t want[32], const uint16_t *px, size_t k)
{
    static uint16_t sub[BIG_K];
    uint8_t d[32];
    for (size_t j = 0; j < k; j++) sub[j] = px[j * STRIDE];
    wally_sha256((const unsigned char *)sub, k * sizeof sub[0], d, sizeof d);
    kiss_entropy_mix(want, d, want);
}

// The frame that fills the bar is credited whole, so the bar can end past the
// target: 57 from a frame an eighth of which moved, then ten at the cap.
static void test_overshoot(void)
{
    uint8_t out[32], want[32] = {0};
    s_lcg = 31337;
    noise(s_a, BIG_N);
    kiss_cament_reset();
    frame(s_a, BIG_N);
    memcpy(s_b, s_a, sizeof s_b);
    for (int j = 0; j < 100; j++) s_b[(size_t)j * STRIDE] ^= 0x0400;   // green by 32
    ok("overshoot: the opening frame earns 57", frame(s_b, BIG_N) == 57);
    fold_want(want, s_b, BIG_K);
    for (int i = 0; i < 9; i++) {
        noise(s_a, BIG_N);
        frame(s_a, BIG_N);
        fold_want(want, s_a, BIG_K);
    }
    ok("overshoot: nine more leave it short", kiss_cament_accum() == 1137);
    ok("overshoot: and no chain is handed out", kiss_cament_take(out) != 0);
    noise(s_a, BIG_N);
    ok("overshoot: the filling frame is credited whole", frame(s_a, BIG_N) == 120);
    fold_want(want, s_a, BIG_K);
    ok("overshoot: the bar ends past the target", kiss_cament_accum() == 1257);
    ok("overshoot: the chain is handed out", kiss_cament_take(out) == 0);
    // A frame that earned part of the cap is in the chain like any other.
    ok("overshoot: a part credited frame is in the chain", memcmp(out, want, 32) == 0);

    // Past the target the bar is done growing, wherever it ended. The frame
    // still goes into the chain.
    noise(s_a, BIG_N);
    ok("overshoot: past the target a frame earns nothing more", frame(s_a, BIG_N) == 0);
    ok("overshoot: and the bar stays where it ended", kiss_cament_accum() == 1257);
    fold_want(want, s_a, BIG_K);
    ok("overshoot: but that frame is still folded",
       kiss_cament_take(out) == 0 && memcmp(out, want, 32) == 0);
}

// A frame that earns nothing still becomes what the next frame is compared
// with. Cover the lens over a view and uncover it: the view coming back is
// new against the dark frame, whatever it was before. Along the way the
// reason has to follow each frame, from every state into every other.
static void test_rejected_frame_is_the_baseline(void)
{
    s_lcg = 606;
    noise(s_a, BIG_N);
    memset(s_b, 0, sizeof s_b);
    kiss_cament_reset();
    frame(s_a, BIG_N);
    ok("a view held still earns nothing", frame(s_a, BIG_N) == 0);
    ok("held still: the reason is STILL", kiss_cament_reason() == KISS_CAMENT_STILL);
    ok("covering it earns nothing", frame(s_b, BIG_N) == 0);
    ok("STILL gives way to DARK", kiss_cament_reason() == KISS_CAMENT_DARK);
    ok("the same view uncovered is new against the dark frame", frame(s_a, BIG_N) == 120);
    ok("DARK gives way to OK", kiss_cament_reason() == KISS_CAMENT_OK);
    ok("covering it again earns nothing", frame(s_b, BIG_N) == 0);
    ok("OK gives way to DARK", kiss_cament_reason() == KISS_CAMENT_DARK);
    frame(s_a, BIG_N);
    ok("held still once more: the reason is STILL",
       frame(s_a, BIG_N) == 0 && kiss_cament_reason() == KISS_CAMENT_STILL);
    noise(s_b, BIG_N);
    ok("a new view after a still one earns the cap", frame(s_b, BIG_N) == 120);
    ok("STILL gives way to OK", kiss_cament_reason() == KISS_CAMENT_OK);
}

// The same for a frame turned down as STILL that is not an exact repeat. Two
// frames in a row each move a different 2 percent of the samples. Each is
// measured from the frame before it, so each is 2 percent and earns nothing.
// Measured from the first frame the second would be 4 percent and earn 19.
static void test_still_frame_is_the_baseline(void)
{
    s_lcg = 808;
    noise(s_a, BIG_N);
    kiss_cament_reset();
    frame(s_a, BIG_N);
    memcpy(s_b, s_a, sizeof s_b);
    for (int j = 0; j < 16; j++) s_b[(size_t)j * STRIDE] ^= 0x0400;
    ok("a first small change earns nothing", frame(s_b, BIG_N) == 0);
    for (int j = 16; j < 32; j++) s_b[(size_t)j * STRIDE] ^= 0x0400;
    ok("a second small change is measured from the first", frame(s_b, BIG_N) == 0);
    ok("two small changes: the reason is STILL", kiss_cament_reason() == KISS_CAMENT_STILL);

    kiss_cament_reset();
    frame(s_a, BIG_N);
    ok("both changes at once are 4 percent and earn 19", frame(s_b, BIG_N) == 19);
}

// Only green is compared. Every sample's red and blue turned over, green left
// as it was, is a view that has not moved.
static void test_green_only(void)
{
    s_lcg = 565;
    noise(s_a, BIG_N);
    kiss_cament_reset();
    frame(s_a, BIG_N);
    memcpy(s_b, s_a, sizeof s_b);
    for (size_t j = 0; j < BIG_K; j++) s_b[j * STRIDE] ^= 0xF81F;
    ok("red and blue alone are not movement", frame(s_b, BIG_N) == 0);
    ok("red and blue alone: the reason is STILL", kiss_cament_reason() == KISS_CAMENT_STILL);
}

// 1199 is not 1200. One frame worth 57, one worth 62 and nine at the cap leave
// the bar a single point short: nothing is handed out, and the next frame is
// still credited.
static void test_one_point_short(void)
{
    uint8_t out[32];
    s_lcg = 1199;
    noise(s_a, BIG_N);
    kiss_cament_reset();
    frame(s_a, BIG_N);
    memcpy(s_b, s_a, sizeof s_b);
    for (int j = 0; j < 100; j++) s_b[(size_t)j * STRIDE] ^= 0x0400;
    ok("one point short: 12 percent moved earns 57", frame(s_b, BIG_N) == 57);
    for (int j = 100; j < 204; j++) s_b[(size_t)j * STRIDE] ^= 0x0400;
    ok("one point short: 13 percent moved earns 62", frame(s_b, BIG_N) == 62);
    for (int i = 0; i < 9; i++) { noise(s_a, BIG_N); frame(s_a, BIG_N); }
    ok("one point short: the bar stands at 1199", kiss_cament_accum() == 1199);
    ok("one point short: 1199 hands out nothing", kiss_cament_take(out) != 0);
    noise(s_a, BIG_N);
    ok("one point short: at 1199 a frame is still credited", frame(s_a, BIG_N) == 120);
    ok("one point short: and then the chain is handed out", kiss_cament_take(out) == 0);
}

// A frame one pixel longer than a whole number of strides: that last pixel
// sits exactly on the walk and is sampled, 65 samples and not 64.
static void test_last_sample(void)
{
    static uint16_t px[SMALL_N + 1];
    uint8_t want[32] = {0}, got[32] = {0};
    kiss_cament_reset();
    s_lcg = 227;
    for (int f = 0; f < 11; f++) {
        noise(px, SMALL_N + 1);
        frame(px, SMALL_N + 1);
        if (f) fold_want(want, px, SMALL_K + 1);
    }
    ok("one pixel past a stride: the bar fills", kiss_cament_take(got) == 0);
    ok("the pixel at the last full stride is sampled", memcmp(want, got, 32) == 0);
}

// The same eleven frames with a covered lens and a frozen repeat in between.
// Neither earns anything, so neither may reach the chain.
static void test_unearned_frames_stay_out(void)
{
    uint8_t out[32];
    char hex[65];
    kiss_cament_reset();
    s_lcg = 12345;
    for (int i = 0; i < 11; i++) {
        noise(s_a, SMALL_N);
        frame(s_a, SMALL_N);
        if (i == 3) {
            memset(s_b, 0, SMALL_N * sizeof s_b[0]);
            ok("in a live session a covered frame earns nothing", frame(s_b, SMALL_N) == 0);
        }
        if (i == 6)
            ok("in a live session a repeated frame earns nothing", frame(s_a, SMALL_N) == 0);
        if (i == 8) {
            // A reading with no fold after it, as in a frozen session.
            stripes(s_b, SMALL_N, 16, 3);
            kiss_cament_read(s_b, SMALL_N, s_hist);
        }
    }
    ok("the bar filled all the same", kiss_cament_take(out) == 0);
    hex32(out, hex);
    ok("unearned frames are not folded into the chain", strcmp(hex, LIVE_CHAIN) == 0);
}

// The floor, exactly. Sixteen values in equal shares read 4.0 bits, which is
// ten tenths over the floor, doubled. Eight read 3.0 bits, which is the floor
// itself and earns nothing. Each frame is the last one shifted by a pixel, so
// every sample moves and novelty takes nothing off.
static void test_floor(void)
{
    kiss_cament_reset();
    stripes(s_a, SMALL_N, 16, 0);
    frame(s_a, SMALL_N);
    stripes(s_a, SMALL_N, 16, 1);
    ok("4.0 bits: one tenth over the floor earns two", frame(s_a, SMALL_N) == 20);
    ok("4.0 bits: the reading is 40", kiss_cament_meter() == 40);
    ok("4.0 bits: the reason is OK", kiss_cament_reason() == KISS_CAMENT_OK);

    kiss_cament_reset();
    stripes(s_a, SMALL_N, 8, 0);
    frame(s_a, SMALL_N);
    stripes(s_a, SMALL_N, 8, 1);
    ok("3.0 bits: exactly at the floor earns nothing", frame(s_a, SMALL_N) == 0);
    ok("3.0 bits: the reading is 30", kiss_cament_meter() == 30);
    ok("3.0 bits: the reason is DARK", kiss_cament_reason() == KISS_CAMENT_DARK);

    // Twelve colours in equal shares read 3.585 bits. The reading is cut to
    // tenths, never rounded up to the next one.
    stripes(s_a, 12000, 12, 0);
    kiss_cament_read(s_a, 12000, s_hist);
    ok("3.58 bits: the reading is cut to 35, not rounded to 36", kiss_cament_meter() == 35);

    // Every one of the 65536 colours is its own bin. Eight greens, each in two
    // blues one step apart, are sixteen colours and read 4.0 bits, not 3.0.
    for (size_t i = 0; i < 16000; i++)
        s_a[i] = (uint16_t)((((i % 8) * 4u) << 5) | ((i / 8) % 2));
    kiss_cament_read(s_a, 16000, s_hist);
    ok("two blues one step apart are two colours", kiss_cament_meter() == 40);

    // And each bin weighs what it holds. A half, a quarter and two eighths
    // read 1.75 bits, where four equal shares would read 2.0.
    static const uint16_t four[8] = { 0x0000, 0x0000, 0x0000, 0x0000,
                                      0x07E0, 0x07E0, 0xF800, 0x001F };
    for (size_t i = 0; i < 8000; i++) s_a[i] = four[i % 8];
    kiss_cament_read(s_a, 8000, s_hist);
    ok("unequal shares read 1.75 bits", kiss_cament_meter() == 17);
}

// Novelty. s_a is a detailed frame; s_b is the same frame with the green of
// `count` of its 800 samples pushed by `step`. Only sampled pixels are
// touched, so the count that moved is known exactly.
static int moved_frame(int count, int step)
{
    kiss_cament_reset();
    frame(s_a, BIG_N);
    memcpy(s_b, s_a, sizeof s_b);
    for (int j = 0; j < count; j++) {
        size_t i = (size_t)j * STRIDE;
        unsigned g = (s_b[i] >> 5) & 0x3F;
        g = g + (unsigned)step <= 63 ? g + (unsigned)step : g - (unsigned)step;
        s_b[i] = (uint16_t)((s_b[i] & ~(0x3Fu << 5)) | (g << 5));
    }
    return frame(s_b, BIG_N);
}

static void test_novelty(void)
{
    s_lcg = 4242;
    noise(s_a, BIG_N);

    ok("2 percent moved: treated as frozen", moved_frame(16, 32) == 0);
    ok("2 percent moved: the reason is STILL", kiss_cament_reason() == KISS_CAMENT_STILL);
    ok("3 percent moved: earns 3/25 of the cap", moved_frame(24, 32) == 14);
    ok("3 percent moved: the reason is OK", kiss_cament_reason() == KISS_CAMENT_OK);
    ok("12 percent moved: earns 12/25 of the cap", moved_frame(100, 32) == 57);
    ok("24 percent moved: earns 24/25 of the cap", moved_frame(199, 32) == 115);
    ok("25 percent moved: earns the whole cap", moved_frame(200, 32) == 120);

    ok("every sample one green step off: noise, not movement", moved_frame(BIG_K, 1) == 0);
    ok("one green step: the reason is STILL", kiss_cament_reason() == KISS_CAMENT_STILL);
    ok("every sample two green steps off: movement", moved_frame(BIG_K, 2) == 120);

    // A little detail and a little movement: ten colours read 3.3 bits, three
    // tenths over the floor, doubled to 6. With 3 percent moved that is 6 * 3
    // / 25, which is nothing, and nothing is STILL, not a credit of zero.
    stripes(s_a, BIG_N, 10, 0);
    ok("3.3 bits, a quarter moved: earns 6", moved_frame(200, 32) == 6);
    ok("3.3 bits, a quarter moved: the reason is OK", kiss_cament_reason() == KISS_CAMENT_OK);
    ok("3.3 bits, 3 percent moved: rounds to nothing", moved_frame(24, 32) == 0);
    ok("rounded to nothing: the reason is STILL", kiss_cament_reason() == KISS_CAMENT_STILL);
    ok("rounded to nothing: the bar stays empty", kiss_cament_accum() == 0);

    // Part credit off a base under the cap: sixteen colours earn 20, and with
    // 12 percent moved that is 20 * 12 / 25, cut to 9.
    stripes(s_a, BIG_N, 16, 0);
    ok("4.0 bits, 12 percent moved: earns 9", moved_frame(100, 2) == 9);
    ok("4.0 bits, 12 percent moved: the reason is OK", kiss_cament_reason() == KISS_CAMENT_OK);
}

// A reading with no fold after it is a session that has already been frozen:
// the figure on the screen follows the frame, and nothing else moves. If the
// covered frame below became the baseline, the frame after it would look new
// and be credited.
static void test_reading_only(void)
{
    s_lcg = 99;
    noise(s_a, BIG_N);
    kiss_cament_reset();
    frame(s_a, BIG_N);
    noise(s_b, BIG_N);
    ok("a second live frame is credited", frame(s_b, BIG_N) == 120);
    memset(s_a, 0, sizeof s_a);
    kiss_cament_read(s_a, BIG_N, s_hist);
    ok("reading only: the reading follows the frame", kiss_cament_meter() == 0);
    ok("reading only: the bar is untouched", kiss_cament_accum() == 120);
    ok("reading only: the reason is untouched", kiss_cament_reason() == KISS_CAMENT_OK);
    ok("reading only: the baseline is untouched", frame(s_b, BIG_N) == 0);
    ok("so the repeat reads as STILL", kiss_cament_reason() == KISS_CAMENT_STILL);

    ok("no frame earns nothing", kiss_cament_fold(NULL, BIG_N) == 0);
    ok("no pixels earn nothing", kiss_cament_fold(s_b, 0) == 0);
    ok("and neither touches the bar", kiss_cament_accum() == 120);
    kiss_cament_read(s_b, BIG_N, s_hist);
    int was = kiss_cament_meter();
    kiss_cament_read(NULL, BIG_N, s_hist);
    kiss_cament_read(s_a, BIG_N, NULL);
    kiss_cament_read(s_a, 0, s_hist);
    ok("a reading with nothing to read leaves the last one", kiss_cament_meter() == was && was > 0);
    ok("take refuses a NULL buffer", kiss_cament_take(NULL) != 0);
}

// A frame with more pixels than the subsample holds: the walk stops at
// KISS_CAMENT_SUB_MAX samples and hashes exactly those.
static void test_oversized_frame(void)
{
    const size_t k_all = (size_t)KISS_CAMENT_SUB_MAX + 500;
    const size_t n = k_all * STRIDE;
    uint16_t *px = malloc(n * sizeof *px);
    uint16_t *sub = malloc(KISS_CAMENT_SUB_MAX * sizeof *sub);
    uint8_t want[32] = {0}, got[32] = {0}, d[32];
    if (!px || !sub) { ok("oversized frame: buffers", 0); free(px); free(sub); return; }

    kiss_cament_reset();
    s_lcg = 2026;
    int each = 1;
    for (int f = 0; f < 11; f++) {
        noise(px, n);
        int earned = frame(px, n);
        if (f == 0) continue;
        if (earned != KISS_CAMENT_FRAME_CAP) each = 0;
        for (size_t j = 0; j < KISS_CAMENT_SUB_MAX; j++) sub[j] = px[j * STRIDE];
        wally_sha256((const unsigned char *)sub, KISS_CAMENT_SUB_MAX * sizeof *sub,
                     d, sizeof d);
        kiss_entropy_mix(want, d, want);
    }
    ok("oversized frame: every frame earns the cap", each);
    ok("oversized frame: the bar fills", kiss_cament_take(got) == 0);
    ok("oversized frame: only the first SUB_MAX samples are hashed",
       memcmp(want, got, 32) == 0);
    free(px);
    free(sub);
}

// Nothing carries from one session into the next.
static void test_sessions(void)
{
    uint8_t out[32];
    char hex[65];
    s_lcg = 5;
    kiss_cament_reset();
    for (int i = 0; i < 11; i++) { noise(s_a, SMALL_N); frame(s_a, SMALL_N); }
    ok("a first session fills", kiss_cament_take(out) == 0);

    // Wipe alone, no reset after it: the known frames have to give the known
    // chain, which they only do from a chain and a baseline that are gone.
    kiss_cament_wipe();
    ok("wipe empties the bar", kiss_cament_accum() == 0);
    ok("wipe: no chain is handed out", kiss_cament_take(out) != 0);
    s_lcg = 12345;
    noise(s_a, SMALL_N);
    ok("wipe: the first frame is a baseline again", frame(s_a, SMALL_N) == 0);
    for (int i = 0; i < 10; i++) { noise(s_a, SMALL_N); frame(s_a, SMALL_N); }
    ok("a session after a wipe fills", kiss_cament_take(out) == 0);
    hex32(out, hex);
    ok("wipe clears the chain", strcmp(hex, LIVE_CHAIN) == 0);

    // Reset alone, no wipe before it: the same has to hold.
    kiss_cament_reset();
    ok("reset opens on DARK", kiss_cament_reason() == KISS_CAMENT_DARK);
    ok("reset clears the reading", kiss_cament_meter() == 0);
    ok("reset empties the bar", kiss_cament_accum() == 0);
    s_lcg = 12345;
    noise(s_a, SMALL_N);
    ok("reset alone: the first frame is a baseline again", frame(s_a, SMALL_N) == 0);
    for (int i = 0; i < 10; i++) { noise(s_a, SMALL_N); frame(s_a, SMALL_N); }
    ok("a session after a reset fills", kiss_cament_take(out) == 0);
    hex32(out, hex);
    ok("reset alone starts a fresh chain", strcmp(hex, LIVE_CHAIN) == 0);
    kiss_cament_wipe();
}

int test_cament(void)
{
    fails = 0;
    printf("\n-- camera entropy --\n");
    test_covered_lens();
    test_frozen_view();
    test_live_view();
    test_overshoot();
    test_rejected_frame_is_the_baseline();
    test_still_frame_is_the_baseline();
    test_green_only();
    test_one_point_short();
    test_last_sample();
    test_unearned_frames_stay_out();
    test_floor();
    test_novelty();
    test_reading_only();
    test_oversized_frame();
    test_sessions();
    return fails;
}
