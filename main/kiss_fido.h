// The FIDO2 part of a security key, spoken over the USB smartcard path
// (kiss_ccid.c) the way a phone speaks it over NFC (CTAP 2 "NFCCTAP").
//
// Only one thing is asked of it: hmac-secret. At setup the key makes a
// credential that it keeps nowhere (non-resident: the credential id it
// returns is the credential, wrapped under a key that never leaves it), so
// nothing on the key shows it was ever used here. Later, given that id and a
// 32 byte salt, the key answers HMAC-SHA256(its secret for that credential,
// salt): the same 32 bytes every time, and nothing anyone could compute
// without that very key. Every answer needs a touch; the key refuses without
// one.
//
// The salt and the answer cross the cable encrypted under a fresh ECDH
// secret (PIN/UV auth protocol 1, CTAP 2.1 section 6.5.6), the oldest one,
// so YubiKey 5 keys from before CTAP 2.1 answer too.
//
// Pure protocol over a kiss_sc_xfer_fn, like kiss_satocard.c, so the host
// tests drive it against an emulated key.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kiss_satocard.h"   // kiss_sc_xfer_fn, kiss_sc_rng_fn

#define FIDO_OK            0
#define FIDO_ERR_IO       -1   // the transport failed: unplugged
#define FIDO_ERR_NOT_FIDO -2   // no FIDO2 part answering on this path
#define FIDO_ERR_NO_HMAC  -3   // a FIDO2 key without hmac-secret
#define FIDO_ERR_PIN      -4   // the key wants its FIDO PIN for this
#define FIDO_ERR_NOT_MINE -5   // the key does not know this credential
#define FIDO_ERR_TOUCH    -6   // nobody touched it in time
#define FIDO_ERR_CANCEL   -7   // keep_going said stop
#define FIDO_ERR_REPLY    -8   // an answer this file does not accept
#define FIDO_ERR_ARG      -9

#define FIDO_CRED_MAX  128     // YubiKeys return 64
#define FIDO_CRED_MIN   16
#define FIDO_SALT_LEN   32
#define FIDO_ANSWER_LEN 32

// ECDH on P-256. peer is the key's public point (x || y). Make a fresh key
// pair, return its public point in mine (x || y) and the x coordinate of the
// shared point in z. 0 on success.
typedef int (*kiss_fido_ecdh_fn)(const uint8_t peer[64], uint8_t mine[64],
                                 uint8_t z[32]);

typedef struct {
    kiss_sc_xfer_fn xfer;
    void *ctx;
    kiss_sc_rng_fn rng;
    kiss_fido_ecdh_fn ecdh;
    // Asked about every 100 ms while the key waits for a touch; false sends
    // the key a cancel. NULL waits until the key itself gives up.
    bool (*keep_going)(void);
    // The wait between those questions; NULL is no wait (tests).
    void (*sleep_ms)(int ms);
} kiss_fido_io;

// Select the FIDO part. FIDO_OK when one answers.
int kiss_fido_select(const kiss_fido_io *io);

// Make the credential (one touch). cred gets its id, at most FIDO_CRED_MAX.
int kiss_fido_make(const kiss_fido_io *io, uint8_t cred[FIDO_CRED_MAX],
                   size_t *cred_len);

// The key's answer for this credential and salt (one touch).
int kiss_fido_answer(const kiss_fido_io *io, const uint8_t *cred,
                     size_t cred_len, const uint8_t salt[FIDO_SALT_LEN],
                     uint8_t answer[FIDO_ANSWER_LEN]);
