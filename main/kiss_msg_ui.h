// The message signing screens: reached from SIGN's MESSAGE tab, whose scanner
// hands over the one QR code of text it read (main/kiss_msgsign.h says what
// that text must be).
#pragma once
#include "lvgl.h"
#include <stdbool.h>
#include <stddef.h>

// Review the scanned text and open the screen it earns: the address and the
// whole message with the slide that signs, or a refusal that says which rule
// the request broke. The text is copied. done runs when the owner leaves,
// signed or not.
void kiss_msg_ui_open(lv_obj_t *parent, const char *txt, size_t len,
                      void (*done)(void));

bool kiss_msg_ui_active(void);
void kiss_msg_ui_close(void);   // idle lock: drop the screen and the request
