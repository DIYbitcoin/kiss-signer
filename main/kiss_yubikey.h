// The YubiKey's Authenticator (OATH) applet, used for one thing: proving that
// the owner's own YubiKey is plugged in, for the ways in (kiss_duress.h).
//
// Setup stores a random 32 byte secret on the YubiKey as an ordinary
// Authenticator entry, HMAC-SHA256 and no touch, and this device keeps no
// copy. Afterwards the device sends its stored 8 byte challenge and gets back
// the full 32 byte HMAC, which only a YubiKey holding that secret can make.
// The device keeps a salted hash of that answer, never the answer itself.
//
// Pure protocol over kiss_sc_xfer_fn, the same transport the Satochip card
// uses: the device passes kiss_usbcard_xfer, the host tests an emulated
// applet. Written from Yubico's YKOATH protocol description.
//
// Nothing here ever touches the YubiKey's other applets, and the NFC side is
// never used: the signer has no NFC reader.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kiss_satocard.h"   // kiss_sc_xfer_fn

#define YK_OK            0
#define YK_ERR_IO       -1   // the transport failed: unplugged
#define YK_ERR_NOT_OATH -2   // no Authenticator applet: not a YubiKey
#define YK_ERR_PASSWORD -3   // the Authenticator has a password set
#define YK_ERR_NO_ENTRY -4   // no entry by that name on this YubiKey
#define YK_ERR_FULL     -5   // the YubiKey has no room for another entry
#define YK_ERR_REPLY    -6   // an answer this file does not accept
#define YK_ERR_ARG      -7   // a bad argument from the caller

#define YK_NAME_MAX   32     // the applet allows 64; the entry name is short
#define YK_SECRET_LEN 32
#define YK_CHAL_LEN    8
#define YK_ANSWER_LEN 32

// Select the Authenticator applet. A YubiKey whose Authenticator has a
// password answers YK_ERR_PASSWORD, which this signer does not support.
int kiss_yk_select(kiss_sc_xfer_fn xfer, void *ctx);

// Store secret under name, replacing any entry of that name. HMAC-SHA256,
// 6 digits, no touch. Call kiss_yk_select first.
int kiss_yk_put(kiss_sc_xfer_fn xfer, void *ctx, const char *name,
                const uint8_t secret[YK_SECRET_LEN]);

// The full HMAC of chal under the entry called name. Call kiss_yk_select
// first.
int kiss_yk_calculate(kiss_sc_xfer_fn xfer, void *ctx, const char *name,
                      const uint8_t chal[YK_CHAL_LEN],
                      uint8_t answer[YK_ANSWER_LEN]);

// Remove the entry called name. YK_ERR_NO_ENTRY when there is none.
int kiss_yk_delete(kiss_sc_xfer_fn xfer, void *ctx, const char *name);
