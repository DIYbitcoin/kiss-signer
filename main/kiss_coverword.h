// The cover word, recognised by shape.
//
// This lived as two file statics in main.c, which is the reason a real bug
// survived to a device test: main.c links into no test binary, so nothing on
// the host could ever draw a shape at the recogniser and ask what it said.
// "KIS" -- three letters -- opened the decoy, and every gate was green.
//
// Integer geometry only, no LVGL, for exactly the reason kiss_gword.h states
// for itself: the desktop runner has to be able to hammer it with the shapes
// this panel actually sees. See sim/test_coverword.c.
//
// Nothing in this path is called kiss_ or KISS_, deliberately. kiss_ is the
// product namespace -- it is on 61 modules, the fonts, the NVS namespaces and
// the build macros -- so a reviewer who greps for it to find the decoy opener
// gets 1300 hits and no signal. cw_ and cover_ name this feature and nothing
// else, which makes `grep -rn cover main/` the one search that finds every
// line of the way in. The letters K-I-S-S the owner actually draws are still
// KISS; they live in the comments and in the shapes, not in the symbols.
#pragma once
#include <stdbool.h>
#include "kiss_gword.h"   // gw_template_t
#include <stdint.h>
#include "kiss_board.h"   // SX: the corner box is drawn on the wide canvas

// Points accepted in one call. Matches GEST_MAX in main.c, which is the buffer
// the collector fills.
#define CW_MAX_PTS 384

// A finger that rolls less than this many pixels both ways is a tap, which
// starts the game rather than a drawing. A physical size, not scaled: see the
// collector in main.c, which uses this number.
#define CW_TAP_BOX 22

// Does the drawing END with KISS? The same reader as cw_match, asked of every
// tail of the drawing that starts where a stroke starts, so a fumbled first
// attempt followed by a clean KISS still opens the decoy without waiting for
// the panel to clear.
bool cw_match_tail(const int *xs, const int *ys, const uint8_t *sid, int n);

// Could this drawing be the opening strokes of KISS? Its leftmost letter reads
// as a K and it has no more than three letters. The word screen refuses a
// word like that, and the cover never takes the owner's word while the whole
// drawing reads so (main.c): KISS drawn slowly, with pauses, must never reach
// the passphrase keyboard on its opening letters.
bool cw_could_start_kiss(const int *xs, const int *ys, const uint8_t *sid,
                         int n);

// Why a word written at setup cannot be the owner's word, or CW_WORD_OK.
enum {
    CW_WORD_OK = 0,
    CW_WORD_KISS,       // some run of its strokes reads as KISS
    CW_WORD_TOO_LONG,   // more strokes than the device keeps
    CW_WORD_TAP,        // its first stroke is a tap, which starts the game
    CW_WORD_KISS_START, // it could be the first letters of KISS
    CW_WORD_SMALL,      // too small or too short to keep as a word
};
// The word is checked at the size it would be drawn on the cover (scaled up
// when it was written small), so what passes here reads the same there.
int cw_word_refusal(const int *xs, const int *ys, const uint8_t *sid, int n);

// The whole word screen decision for one writing: cw_word_refusal, then the
// template (out, when CW_WORD_OK), then its shape against the opening strokes
// of KISS (gw_is_kiss_start). The word screen and its tests both go through
// this, so a test of a word is a test of what the screen does with it.
int cw_word_check(const int *xs, const int *ys, const uint8_t *sid, int n,
                  gw_template_t *out);

// Does this drawing match the cover word? The built-in one is the letters
// K-I-S-S; an owner who enrols their own goes through kiss_gword.c instead,
// and main.c asks that one first.
//
// xs/ys are the accumulated points of the whole draw, sid[i] the stroke each
// point belongs to (any monotone numbering; only changes matter), n the point
// count, strokes the number of pen lifts.
//
// Lenient on the letter shapes and strict on what tells a WORD from a smudge:
// this opens the DECOY, so a fumbled shape costs the owner nothing, while a
// tap or one flat swipe must never fire it.
bool cw_match(const int *xs, const int *ys, const uint8_t *sid,
                int n, int strokes);

// ---- the two tap way in, on a test network only ----------------------------
//
// Drawing the word is the right cost for a device holding coins and the wrong
// one for the twentieth lock/unlock of a testing afternoon. So when the network
// setting is not mainnet, two taps in the top left corner of the game menu open
// the same door the bare word opens. main.c owns that condition; this file owns
// the pair, because main.c links into no test binary and the header above
// explains at length what that costs.
//
// Deliberately NOT a shape, a hold, or anything the recogniser could confuse
// with ink: a tap is already a distinct answer in the collector (one stroke,
// bbox under 22px) and the corner is already spoken for -- it is where the logo
// sits on the home screen, so lock and unlock end up the same place.
#define CW_QT_BOX SX(120) // the corner, px from the top left, on the wide canvas
#define CW_QT_MS  800     // the second tap has this long to land

// Is this tap inside the corner? main.c asks BEFORE cw_quick_tap, because a tap
// in the corner must also stop starting the game, and a tap outside it must not.
bool cw_quick_zone(int x, int y);

// Feed every tap. True exactly once, on the tap that closes a pair. A tap
// outside the corner, or one that arrives late, is the first of a fresh pair
// rather than nothing -- a stale arm must never make the NEXT single tap open
// the signer.
bool cw_quick_tap(int x, int y, uint32_t now_ms);

// Disarm. Called when the signer locks, so a tap from an earlier session cannot
// pair with a fresh one.
void cw_quick_reset(void);
