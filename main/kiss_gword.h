// A word the owner writes, matched by SHAPE.
//
// The device does not read letters and this does not teach it to. It learns
// what one particular draw looks like, normalised, and later asks whether a new
// draw looks like the same thing. So the owner can write whatever they can
// write twice: a word, initials, digits, a squiggle. What is stored is a
// picture of the movement, not the letters in it.
//
// That is the honest limit, and it is worth being clear about which way it
// cuts. Nothing here can tell an owner they wrote "BITCOIN" -- it can only tell
// them this draw is or is not the draw it was taught. In exchange it costs no
// handwriting classifier, no per-letter training and no alphabet, and it works
// the same in every language on a device that speaks 21 of them.
//
// It is NOT a key. The passphrase is the key. This is a door, and a wrong draw
// opens nothing and says nothing, so the threshold below is set to be kind to
// a real hand rather than tight against an imagined attacker: a false reject
// costs the owner their device, a false accept costs them nothing that the
// passphrase was not already holding.
//
// Integer geometry only, no LVGL, so the desktop runner can hammer it with the
// shapes this panel actually sees. Same reasoning as kiss_duress.c.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kiss_board.h"   // SX/SY: the sampling step is on the wide canvas

// Points a draw is resampled to. 32 is enough to keep the shape of a four
// letter word and small enough that the whole template is 66 bytes of NVS.
#define GW_PTS 32

// Normalised so two draws of the same word compare regardless of where on the
// panel they were made or how big. Coordinates run about -100..100.
typedef struct {
    int8_t  x[GW_PTS];
    int8_t  y[GW_PTS];
    uint8_t strokes;      // pen lifts, matched exactly: see gw_distance
    uint8_t set;          // 0 = nothing stored here
} gw_template_t;

// The largest distance still counted as the same word. Exposed so enrolment,
// unlock and the tests cannot drift apart on it.
#define GW_MATCH_MAX 26

// The shape of a raw draw, for the same reason and after they drifted anyway.
// GW_MATCH_MAX was exposed here and the two numbers that decide what a draw
// even IS were left one in each collector: enrolment took 512 points and folded
// every stroke past its twelfth into the twelfth, unlock took 384 and kept
// every boundary. A word between 385 and 512 points, or of more than twelve
// strokes, could be written twice, confirmed, saved -- and then never open the
// device, because `strokes` is matched exactly (see gw_template_t) and the
// points beyond 384 were never sampled. The owner's only symptom is a signer
// that stopped answering to them.
//
// 384 is unlock's budget and therefore the real one: it is what the panel can
// hand gw_make, and nothing that cannot be reproduced there is worth storing
// here. Enrolment refuses a word of more than GW_MAX_STROKES strokes outright
// (cw_word_refusal) rather than storing one the cover could never read.
#define GW_MAX_PTS     384
#define GW_MAX_STROKES 12

// Build a template from a raw draw. `sid` is the stroke id per point, as the
// game's collector already keeps. Returns 0, or -1 when the draw is too small
// or too short to be anybody's word.
int gw_make(const int *xs, const int *ys, const uint8_t *sid, int n,
            gw_template_t *out);

// How far apart two templates are. 0 is identical, higher is worse, and
// INT16_MAX means they are not comparable at all (different stroke counts, or
// either one unset).
int gw_distance(const gw_template_t *a, const gw_template_t *b);

// The same question with the threshold already applied.
bool gw_matches(const gw_template_t *a, const gw_template_t *b);

// Does this word look like the opening strokes of KISS, as KISS is drawn on
// the cover (the K in one, two or three strokes)? The cover takes the word off
// the whole drawing, so a word like that would be drawn by anyone made to draw
// KISS who pauses after those strokes, and the passphrase keyboard would open
// in front of them. The word screen refuses it.
bool gw_is_kiss_start(const gw_template_t *t);

// ---- storage --------------------------------------------------------------
// NVS on device, RAM on host. The stored word opens the real signer; KISS
// opens the decoy whatever is stored here.

// Copy the stored word out. Returns true when there is one.
bool gw_stored_get(gw_template_t *out);
// 1 a word is stored (copied to out when given), 0 none is, -1 the slot could
// not be read. Only 0 is "no word": a fault may hide the owner's.
int gw_stored_state(gw_template_t *out);

// True when a word is stored, without copying it.
bool gw_stored_any(void);

// Persist a word, or pass NULL to clear it. Returns 0 only
// once the write is committed.
//
// Callers must READ IT BACK rather than trust the 0: see store_word in
// kiss_word_ui.c. A device whose flash refuses the write keeps opening on the
// old word, and that is invisible until the day the new one is needed.
int gw_stored_set(const gw_template_t *t);

// A device without a word of its own keeps a stand-in: a random drawing of a
// few strokes that nobody knows and so nobody can draw. Then a stored word
// is on every device, and reading the flash does not say whether its owner
// set one (which would say a real signer exists). Writes one only when no
// word is stored; returns 0 when a word, either kind, is stored afterwards.
int gw_stored_ensure(void (*rng)(uint8_t *out, size_t n));

// The cover and the word screen keep a point only once the finger moved this
// far, so a word written at setup is sampled the way it is read later.
#define GW_STEP_X SX(10)
#define GW_STEP_Y SY(10)

#ifndef ESP_PLATFORM
// Host only: make the NEXT gw_stored_set fail, so the screen that says nothing
// was saved can actually be rendered by the walk and measured in 21 locales.
void gw_test_fail_next_set(void);
void gw_test_fail_next_read(void);
#endif
