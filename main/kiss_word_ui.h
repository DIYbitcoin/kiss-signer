// Writing the owner's word: the drawing that, on the cover, opens the
// passphrase keyboard (see kiss_duress.h for the rule). KISS opens the decoy
// whatever is set here.
//
// Write it, write it again, slide to save. The first writing is refused when
// the cover could mistake it for KISS or for a tap (cw_word_refusal), and the
// screens are the same in both signers, so nothing on them says which signer
// the word opens.
#pragma once

#include <stdbool.h>
#include "lvgl.h"

// From Settings. done_cb runs when the owner leaves, whether or not a word
// was set -- Settings rebuilds itself on it.
void kiss_word_ui_open(lv_obj_t *parent, void (*done_cb)(void));

// From setup, right after a passphrase was chosen: no CANCEL, and a failed
// save goes back to writing. done_cb runs once a word is saved.
void kiss_word_ui_open_setup(lv_obj_t *parent, void (*done_cb)(void));

// True while any of its screens is up (or one is about to be built), so the
// game loop knows the touch panel is not its own. Same contract as
// kiss_duress_ui_active.
bool kiss_word_ui_active(void);

// One touch sample from the game tick, the same one the cover reads, so a word
// is written here exactly as it will be read there. Ignored unless a writing
// screen is up.
void kiss_word_ui_feed(bool pressed, int x, int y);

// The lock's close: screen and pending done callback both dropped, nothing
// handed back. For the idle deadline only.
void kiss_word_ui_lock_close(void);
