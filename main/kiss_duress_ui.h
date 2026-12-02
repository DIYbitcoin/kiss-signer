// The screens around the way in (see kiss_duress.h for the rule). Split from
// kiss_duress.c so the rule there stays linkable into the desktop test runner
// without LVGL. The word itself is written in kiss_word_ui.c.
#pragma once
#include <stdbool.h>
#include "lvgl.h"

// The end of setup with a passphrase. teach (a new seed): three screens on
// the two signers first, then the word. Otherwise (restored words, a new
// passphrase from Settings) straight to the word. Nothing here can be
// skipped or cancelled; done_cb fires once the word is saved.
void kiss_duress_ui_open_setup(lv_obj_t *parent, bool teach,
                               void (*done_cb)(void));

// The one time notice after an update from a build with the swipe: the way
// in changed. OK marks it seen (kiss_duress_notice_done); done_cb fires then.
void kiss_duress_ui_open_notice(lv_obj_t *parent, void (*done_cb)(void));

// True while these screens own the touch input (the game must not also see it).
bool kiss_duress_ui_active(void);

// The lock's close: screen and pending done callback both dropped, nothing
// handed back. For the idle deadline only.
void kiss_duress_ui_lock_close(void);
