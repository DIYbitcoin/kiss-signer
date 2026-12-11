// camera entropy scoring: see kiss_cament.h
#include "kiss_cament.h"

#include <math.h>
#include <string.h>

#include "wally_core.h"
#include "wally_crypto.h"

#include "kiss_crypto.h"   // kiss_entropy_mix: the fold of one frame into the chain

// The meter, the bar and the reason are written by the camera task and read
// by an LVGL timer that redraws a bar, so each is a snapshot and needs no lock.
static volatile int s_meter;            // Shannon estimate of ONE frame, x10
static volatile int s_accum;            // summed across frames, x10
static volatile int s_reason;           // why the last frame scored what it did
static uint8_t  s_chain[32];            // running fold over sampled frames
static uint16_t s_sub[KISS_CAMENT_SUB_MAX];  // strided subsample, hashed per frame
static uint8_t  s_prev[KISS_CAMENT_SUB_MAX]; // last frame's green channel, for novelty
static int      s_prev_ok;              // 0 until the first frame lands

void kiss_cament_reset(void)
{
    s_meter = 0;
    s_accum = 0;
    s_reason = KISS_CAMENT_DARK;
    s_prev_ok = 0;
    memset(s_prev, 0, sizeof s_prev);
    // A fresh chain per session. Carrying one over would mean a holder who
    // backed out and came in again started part filled, on frames they saw
    // during a visit they abandoned.
    wally_bzero(s_chain, sizeof s_chain);
}

void kiss_cament_wipe(void)
{
    wally_bzero(s_chain, sizeof s_chain);
    wally_bzero(s_sub, sizeof s_sub);
    wally_bzero(s_prev, sizeof s_prev);
    s_prev_ok = 0;
    s_accum = 0;
}

void kiss_cament_read(const uint16_t *px, size_t n, uint32_t *hist)
{
    if (!px || !hist || !n)
        return;
    memset(hist, 0, KISS_CAMENT_HIST_BINS * sizeof(uint32_t));
    for (size_t i = 0; i < n; i++) hist[px[i]]++;
    double ent = 0;
    for (unsigned i = 0; i < KISS_CAMENT_HIST_BINS; i++) {
        if (hist[i]) {
            double p = (double)hist[i] / (double)n;
            ent -= p * log2(p);
        }
    }
    s_meter = (int)(ent * 10.0);
}

int kiss_cament_fold(const uint16_t *px, size_t n)
{
    if (!px || !n)
        return 0;

    // Fold this frame into the chain. A subsample rather than the whole frame
    // because wally_sha256 over 1.9MB is software SHA at tens of milliseconds,
    // ten times a second, on the same task that drives the preview. 8KB is
    // free, and 4130 pixels a frame across twenty frames is not a close margin
    // against 256 bits of output.
    size_t k = 0;
    for (size_t i = 0; i < n && k < KISS_CAMENT_SUB_MAX; i += KISS_CAMENT_SUB_STRIDE)
        s_sub[k++] = px[i];

    // Gate one: is there detail at all. Gate two: is any of it new. Both are
    // scored before anything is folded, because a frame that earns nothing has
    // nothing to contribute to the chain either — folding it would only dilute
    // the frames that did earn something with predictable material.
    int add = (s_meter - KISS_CAMENT_FLOOR_X10) * KISS_CAMENT_FRAME_GAIN;
    if (add > KISS_CAMENT_FRAME_CAP) add = KISS_CAMENT_FRAME_CAP;
    if (add <= 0) { add = 0; s_reason = KISS_CAMENT_DARK; }

    size_t moved = 0;
    for (size_t i = 0; i < k; i++) {
        uint8_t g = (uint8_t)((s_sub[i] >> 5) & 0x3F);
        int dg = (int)g - (int)s_prev[i];
        if (dg < 0) dg = -dg;
        if (dg >= KISS_CAMENT_NOV_DELTA) moved++;
        s_prev[i] = g;
    }
    int have_base = s_prev_ok && k;
    s_prev_ok = 1;
    int nov = have_base ? (int)(moved * 100 / k) : 0;
    if (!have_base) {
        // The first frame has no baseline: every sample would read as moved
        // against a zeroed buffer. Score it nothing and say nothing about it —
        // the opening reason set by kiss_cament_reset still stands.
        add = 0;
    } else if (add > 0) {
        if (nov < KISS_CAMENT_NOV_MIN) { add = 0; s_reason = KISS_CAMENT_STILL; }
        else {
            if (nov < KISS_CAMENT_NOV_FULL) add = add * nov / KISS_CAMENT_NOV_FULL;
            if (add <= 0) { add = 0; s_reason = KISS_CAMENT_STILL; }
            else s_reason = KISS_CAMENT_OK;
        }
    }

    int credited = 0;
    if (add > 0) {
        uint8_t d[32];
        if (wally_sha256((const unsigned char *)s_sub, k * sizeof s_sub[0],
                         d, sizeof d) == WALLY_OK &&
            kiss_entropy_mix(s_chain, d, s_chain) == 0) {
            if (s_accum < KISS_CAMENT_TARGET_X10) {
                s_accum += add;
                credited = add;
            }
        }
        wally_bzero(d, sizeof d);
    }
    return credited;
}

int kiss_cament_meter(void)  { return s_meter; }
int kiss_cament_accum(void)  { return s_accum; }
int kiss_cament_reason(void) { return s_reason; }

int kiss_cament_take(uint8_t out[32])
{
    if (!out || s_accum < KISS_CAMENT_TARGET_X10)
        return -1;
    memcpy(out, s_chain, 32);
    return 0;
}
