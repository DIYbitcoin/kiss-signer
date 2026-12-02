// The YUBIKEY row under Settings, SECURITY: set up the YubiKey that opens the
// real signer, check one, replace it, turn it off. See kiss_ykwatch.h for the
// key itself and kiss_duress.h for what it decides.
//
// The first screen is the same whether a YubiKey is set or not, in either
// signer: plug one in, or use the passphrase backup. What comes next depends
// on the key that answers, so nothing here tells someone without that key or
// that passphrase whether one is set.
#pragma once
#include <stdbool.h>

#include "lvgl.h"

void kiss_yubikey_ui_open(lv_obj_t *parent, void (*done_cb)(void));
bool kiss_yubikey_ui_active(void);
// The lock's close: drop the screen and the done callback, stop the key.
void kiss_yubikey_ui_lock_close(void);
