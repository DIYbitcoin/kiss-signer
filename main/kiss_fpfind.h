// FIND BY CODE: the wrong seed word, found by the code under the seed words.
//
// A restore whose seed words give another code than the one on the paper has
// a wrong seed word in it, and the look alike repairs only cover pen slips.
// Here the owner types the 8 character code from the paper, and the signer
// tries every set of seed words one mistake away from the typed ones (one
// seed word changed, or two neighbours swapped) until one gives that code
// (kiss_fpsearch_*, kiss_seed.h). It runs on the second core with a progress
// bar and a STOP; each try that passes the checksum is a full key derivation.
//
// The screens stack over whatever is on show and take every tap. The found
// seed words go to `found` only when the owner takes them, and every copy
// held here is wiped on the way out.
#pragma once
#include <stdbool.h>
#include "lvgl.h"

// `mnemonic`: the typed seed words, 12 or 24 list words, checksum or not.
// `found(m)`: the owner took the seed words that give the code; `m` is wiped
// after the call. `back()`: the owner left with nothing. Either one runs once,
// after these screens are gone.
void kiss_fpfind_open(const char *mnemonic, void (*found)(const char *m),
                      void (*back)(void));
// Gone at once, with a search under way stopped and every copy wiped, and
// neither callback run: the idle wipe, a lock, a torn down setup.
void kiss_fpfind_close(void);
bool kiss_fpfind_active(void);
// A search is under way on the search screen. It takes minutes with nobody
// touching the glass, so the idle deadlines count it as the owner's activity.
bool kiss_fpfind_searching(void);
