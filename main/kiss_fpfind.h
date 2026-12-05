// SEARCH BY FINGERPRINT: the wrong seed word, found by the code under the seed words.
//
// A restore whose seed words give another code than the one on the paper has
// a wrong seed word in it, and the look alike repairs only cover pen slips.
// Here the owner types the 8 character code from the paper, and the signer
// tries every set of seed words a mistake or two away from the typed ones
// (one seed word changed, or up to two misspelled or swapped ones, as
// btcrecover plans it) until one gives that code (kiss_fpsearch_*, kiss_seed.h).
// It runs on the second core with a progress
// bar and a STOP; each try that passes the checksum is a full key derivation.
//
// The screens stack over whatever is on show and take every tap. The found
// seed words go to `found` only when the owner takes them, and every copy
// held here is wiped on the way out.
#pragma once
#include <stdbool.h>
#include "lvgl.h"

// `mnemonic`: the typed seed words, 12 or 24 list words, checksum or not.
// `found(m)`: the owner took the seed words that give the fingerprint; it
// runs with these screens still up and returns whether it took them. Taken,
// the screens close (if `found` has not closed them); refused, they say the
// seed words were not taken. `m` is wiped after the call. `back()`: the owner
// left with nothing, run after these screens are gone.
void kiss_fpfind_open(const char *mnemonic, bool (*found)(const char *m),
                      void (*back)(void));
// The screens go at once and neither callback runs: the idle wipe, a lock, a
// torn down setup. A search under way is stopped; its worker wipes the search
// state on its way out, a moment later, and every other copy goes here.
void kiss_fpfind_close(void);
bool kiss_fpfind_active(void);
