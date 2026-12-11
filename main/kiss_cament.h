// Source 1: what the camera sees, scored and folded one frame at a time.
//
// This is the arithmetic that decides how much a frame is worth, and nothing
// else. It used to sit inside camera_spike.c, which only a board can run, so
// a slip in a gate was found on glass or not at all. Here it takes a frame as
// plain memory and is exercised on the host by sim/test_cament.c. The driver,
// the chip read and the tap that freezes a session stay in camera_spike.c.
//
// The seed is SHA256(chain || hardware TRNG), where the chain is folded from
// EVERY sampled frame the holder shows the camera. The live Shannon estimate
// over one frame's 65536-bin histogram is still computed and still shown, but
// it is now a rate, not a verdict: it says how fast the bar is filling.
//
// This used to gate a single frame at 6.0 bits and refuse anything under it.
// Three things were wrong with that.
//
// It threw away every frame but one. A sampled frame arrives ten times a
// second, and sensor read noise is independent between them while a vignette
// or a hot pixel is not. Chaining twenty frames therefore gathers real
// unpredictability that one frame cannot, and dilutes the fixed pattern
// described below rather than counting it once per attempt.
//
// The refusal bought nothing. kiss_setup folds this chain together with
// esp_fill_random AND the user's tap timing, so a wholly predictable scene
// still leaves the seed no worse than the other two.
//
// And 6.0 was picked against an image with the sensor's black pedestal intact
// and no auto exposure, both of which inflated it. There is no honest way to
// re-derive that number off the device. Accumulating dissolves the question:
// a messy scene fills the bar in about two seconds and a dull one crawls,
// with no constant having to be calibrated against a lens.
//
// What the Shannon number still is not. A histogram is order blind: shuffle
// every pixel in the frame and the estimate does not move. So any FIXED
// pattern the optics and sensor impose on every frame of every device widens
// the histogram and raises the reading without adding one bit anybody could
// not predict. The sensor's black pedestal is now zeroed at source. Lens
// vignetting is not corrected at all: ov02c10_default.json carries no lsc
// section, so the ISP's shading block is never programmed, and correcting it
// needs per lens coefficients measured on a flat field that we do not have.
//
// Which is exactly why a frame is credited with its EXCESS over a floor and
// not with its raw reading. The floor is the part of the histogram width that
// a featureless view produces anyway — vignetting, fixed pattern, the sensor's
// own noise shape. Counting it would pay the holder for pointing at a wall.
//
// A frame under the floor now scores ZERO, and that is the part that changed.
// It used to score a trickle justified as "never stalls": the bar always
// finished, a covered lens included, in about forty seconds. An owner watched
// it fill against a dark surface and called it a bug. It is one. Whether the
// resulting seed was weak is beside the point — sources 2 and 3 still fold
// in — what was broken is that a meter labelled with how much randomness has
// been gathered reported gathering where there was none, which is the exact
// failure this project spends its time auditing other wallets for. Nothing is
// stranded by the change: the screen now says WHY the bar is not moving, a
// dead camera still reaches a wallet through the taps, and DICE is one screen
// back.
//
// The second gate is NOVELTY, and it closes a hole of the same shape. The
// Shannon estimate scores ONE frame in isolation, so a detailed but motionless
// view — a printed photo under a propped device, a pipeline that has stopped
// delivering new buffers — scores high forever while adding almost nothing
// after the first frame. Spatial detail is not new information. So the strided
// subsample's green channel is kept from frame to frame and compared. Green
// because it is 6 bits where blue is 5, and the closest thing in RGB565 to a
// luma channel: it moves first when anything in the scene does.
//
// This is deliberately a test for a FROZEN source and not a steadiness meter.
// A handheld device always passes it, and should: photon shot noise across a
// real scene is genuine unpredictability and there is no reason to make an
// owner wave the thing about. What it refuses is a view that is not arriving.
//
// At 10 sampled frames a second, target 1200:
//   covered lens                 -> 0    -> never fills, and the screen says so
//   frozen view, any detail      -> 0    -> never fills, and the screen says so
//   dark wall      3.5 bits      -> 6    -> ~20s
//   lit wall       4.5 bits      -> 30   -> ~4s
//   a lit desk     6.5 bits      -> 70   -> ~1.8s
//   gravel         8.0 bits      -> 100  -> ~1.2s
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

#define KISS_CAMENT_TARGET_X10  1200    // 20 frames at the knee, ~2s when good
#define KISS_CAMENT_FLOOR_X10   30      // what an empty view reads on its own
#define KISS_CAMENT_FRAME_GAIN  2       // excess over the floor, doubled
#define KISS_CAMENT_FRAME_CAP   120     // so no one frame carries a session
// Novelty, in green steps and in percent of the subsample. Two 6-bit steps is
// about 8/255, above the shot noise a still scene shows in good light and far
// below anything a hand or a scene does. Full credit once a quarter of the
// samples have moved; under KISS_CAMENT_NOV_MIN the frame is treated as not
// arriving and scores nothing, and between the two the credit scales, so a
// view that is only just alive fills slowly rather than lying either way.
#define KISS_CAMENT_NOV_DELTA   2
#define KISS_CAMENT_NOV_MIN     3       // percent of samples, below this = frozen
#define KISS_CAMENT_NOV_FULL    25      // percent of samples for undiluted credit
// About 4130 of the 937,664 pixels, and 20 frames of those against a 256 bit
// output. Prime, and coprime with the 1288 pixel row pitch, so the lattice
// walks instead of landing on the same columns every frame.
#define KISS_CAMENT_SUB_STRIDE  227
#if defined(CONFIG_CAMERA_OV5647)
// The OV5647's 1280x960 is 1,228,800 pixels, about 5414 at this stride, and
// 227 is coprime with 1280 as well. Held at 4200 the walk would stop three
// quarters of the way down and never sample the bottom of the view.
#define KISS_CAMENT_SUB_MAX     5500
#elif defined(CONFIG_CAMERA_OV02C10)
#define KISS_CAMENT_SUB_MAX     4200
#elif defined(ESP_PLATFORM)
#error "no camera sensor is enabled in this board's sdkconfig"
#else
#define KISS_CAMENT_SUB_MAX     5500    // host tests: the larger of the two
#endif

// The histogram the caller lends for the length of one call: one counter per
// RGB565 value. 256KB, so on the device it lives in PSRAM and only while the
// entropy screen is open, which is why this file does not own it.
#define KISS_CAMENT_HIST_BINS   65536u

// Why the bar is doing what it is doing, so the screen can give an instruction
// instead of leaving a stalled bar unexplained. A frame has to clear BOTH gates
// to be credited, and each failure has its own fix, so they are separate codes.
// The values are camera_spike.h's ENT_R_*, which the screens already read.
//   DARK   the view is too flat or too dark to hold detail: aim elsewhere
//   STILL  detailed, but barely changed since the last frame: move
//   OK     the last frame was credited
enum { KISS_CAMENT_OK = 0, KISS_CAMENT_DARK, KISS_CAMENT_STILL };

// Begin a session: a fresh chain, an empty bar, no baseline frame, and the
// reason set to DARK, so the screen opens on the honest state rather than on
// "good, keep going" for the fraction of a second before the first frame.
void kiss_cament_reset(void);

// End a session: wipe the chain, the subsample and the baseline, empty the bar.
void kiss_cament_wipe(void);

// A frame is handled in two steps, and the caller decides between them
// whether the second one runs: a session that has already been frozen still
// wants the reading for the figure on the screen, and nothing else.
//
// Step one, the Shannon reading of one frame of `n` RGB565 pixels. `hist` is
// KISS_CAMENT_HIST_BINS counters of scratch, overwritten. Touches the reading
// and nothing else: not the chain, the bar, the baseline or the reason.
void kiss_cament_read(const uint16_t *px, size_t n, uint32_t *hist);

// Step two, for the SAME frame kiss_cament_read was just given: put it through
// both gates and, if it earns anything, fold it into the chain and add it to
// the bar. Returns the credit this frame added to the bar, x10, and 0 for a
// frame that earned nothing or a bar that was already full. A full bar goes on
// folding every frame that earns something, until the session ends.
int kiss_cament_fold(const uint16_t *px, size_t n);

// One frame's Shannon reading, x10. A rate, not a verdict.
int kiss_cament_meter(void);
// The bar, x10, against KISS_CAMENT_TARGET_X10.
int kiss_cament_accum(void);
// KISS_CAMENT_OK / _DARK / _STILL for the last frame that was put to the gates.
int kiss_cament_reason(void);

// Copy the chain into out[32]. Returns 0 only once the bar is full, nonzero
// otherwise: a part filled chain is never handed out.
int kiss_cament_take(uint8_t out[32]);
