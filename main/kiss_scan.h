// Step 6: QR scan screen. Device: live camera view (camera_spike pipeline) +
// k_quirc decode feeding qr_transport until a full PSBT is assembled. Sim: the
// script injects decoded QR strings via kiss_scan_inject().
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "lvgl.h"

// on_psbt: called with the assembled raw PSBT + the wire format it arrived in
// (QRT_FMT_*), after the scan screen has closed itself.
// on_cancel: user backed out or the result was unusable.
void kiss_scan_open(lv_obj_t *parent,
                      void (*on_psbt)(const uint8_t *psbt, size_t len, int fmt),
                      void (*on_cancel)(void));

// WHAT THIS SCAN IS FOR. One screen, four doors into it, and for the life of
// the component all four said the same thing: "an unsigned transaction cannot
// move coins. you check every amount next.", over an action row offering the SD
// card as the way round. On the address checker that sentence is about a
// different screen entirely and the card is not a route at all; on the
// passphrase door it is both. The wording is the one thing that has to differ
// per door, so it is the one thing the caller passes.
typedef enum {
    KISS_SCAN_TASK_PSBT = 0,   // the coordinator's unsigned transaction
    KISS_SCAN_TASK_ADDR,       // an address to check against these keys
    KISS_SCAN_TASK_BACKUP,     // an encrypted backup
    KISS_SCAN_TASK_PASS,       // a passphrase
    KISS_SCAN_TASK_MSG,        // a message to sign at one of these addresses
} kiss_scan_task_t;

// Raw single-QR mode: the FIRST decoded payload is handed to on_text as-is
// (NUL-terminated) — no PSBT assembly. Same camera/cancel UX.
void kiss_scan_open_raw(lv_obj_t *parent, kiss_scan_task_t task,
                          void (*on_text)(const char *txt, size_t len),
                          void (*on_cancel)(void));

// Where the live preview goes, in the 800x480 landscape space every screen is
// laid out in. The camera writes into this rect directly on device, outside
// LVGL, and the browser simulator positions its <video> over the same one --
// which it was doing from four numbers copied into CSS by hand. Read it here
// instead so there is one rect and not two that agree until one of them moves.
void kiss_scan_view_rect(int *x, int *y, int *w, int *h);

bool kiss_scan_active(void);
void kiss_scan_close(void);   // idle auto-lock: stop camera + drop the screen
// Cancel as if the CLOSE control had been used: tears down AND runs the
// on_cancel callback, so the caller lands back where it came from. Safe to call
// when no scan is open. main.c uses this for a raw-touch escape that does not
// depend on LVGL receiving input while the camera is streaming.
void kiss_scan_cancel(void);
                                // WITHOUT firing on_cancel (nothing reopens)

// Device: the shared touch/camera I2C bus (i2c_master_bus_handle_t), set once
// at boot. void* keeps ESP driver types out of the sim build.
void kiss_scan_set_bus(void *i2c_bus);

// Feed one decoded QR payload (sim script; also the device decode path lands
// here via the poll timer).
void kiss_scan_inject(const char *data, size_t len);
#ifdef SIMULATOR
// What the decoder "sees", for the walk: one of osd_strips.h's OSD_SEARCH,
// OSD_SEEN, OSD_STUCK or OSD_CUTOFF, and how much of the picture the code
// fills in 1/256ths. The desktop has no camera to say it.
void kiss_scan_test_state(int osd, int fill);
#endif
