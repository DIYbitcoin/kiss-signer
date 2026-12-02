// The way in: which signer a drawing on the cover opens.
//
// A BIP39 passphrase already makes a completely different signer from the same
// words, so the decoy needs no new crypto -- it is this seed with an EMPTY
// passphrase. What this module adds is the choice of which one you land in,
// made before the passphrase keyboard is ever drawn.
//
// The threat this answers: a passphrase field on screen is itself a tell. It
// proves there is something to leave out of it, and you can never demonstrate
// that the passphrase you gave was the last one. So the obvious gesture --
// drawing KISS, which is the one an attacker who researched the device would
// try -- opens a real, working, funded signer with no prompt at all.
//
// One rule, the same on every device:
//
//   * KISS opens the decoy. Always, with or without a word or a YubiKey.
//   * The owner's own word, written with a finger at setup (kiss_gword.h),
//     opens the passphrase keyboard.
//   * Anything else opens nothing.
//
// The word is a door, not a key: the passphrase is the key, and drawing any
// word only shows the keyboard, whatever passphrase is then typed.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    WDR_NONE  = -1,   // not a way in: fall through to the game
    WDR_DECOY =  0,   // open the spare now, no prompt
    WDR_REAL  =  1,   // ask for the passphrase
};

// Which signer a finished drawing opens. word: the whole drawing is the
// owner's word (kiss_gword's match AND its exact stroke count). cover: the
// whole drawing reads as KISS (cw_match). Both true opens the decoy, the side
// that is safe to open in front of anyone; with a YubiKey set the word needs
// the owner's key as well, or it too opens the decoy.
//
// Pure, and in this file rather than in main.c, because main.c is not linked
// into any test binary. A routing rule kept there cannot be tested on the host.
int kiss_duress_judge(bool word, bool cover);

// Forget the way in (seed wipe): the word and the YubiKey record. The keys are
// deliberately absent from kiss_seed.c's KEEP_KEYS, so a whole-partition
// erase already takes them; this exists for the host builds and for an
// explicit reset.
// 0 when both are gone, -1 when either erase failed; the YubiKey record is
// left in place whenever the word could not be erased.
int kiss_duress_forget(void);

// Once per device, at boot: erase what older builds stored for the way in
// (the swipe, the old marks word, and a drawn word, which meant the decoy
// then and would open the passphrase keyboard now). True on the boot that did
// it. tell_owner (the device had seed words) leaves a notice owed, which
// stays owed across power cuts until kiss_duress_notice_done.
bool kiss_duress_migrate(bool tell_owner);
bool kiss_duress_notice_owed(void);
void kiss_duress_notice_done(void);

// ---- the YubiKey: something the real signer can also ask for --------------
//
// An owner can make their word open the real signer only with their own
// YubiKey tapped. Without it, the word lands on the decoy, on the same beat
// as KISS, and no screen ever mentions a YubiKey. Someone who learned the
// word, or forced the owner to draw it, still opens the decoy.
//
// This picks which signer opens; it encrypts nothing. The real signer's coins
// stay behind the passphrase exactly as before, so a lost YubiKey loses
// nothing: the passphrase backup removes it (kiss_duress_key_xpub_ok), and the
// seed words plus that backup restore everything anywhere.
//
// The check is made in kiss_duress_judge and nowhere else, so every way in
// passes through it. Writing a new word does not clear it.
enum {
    WDK_OFF = 0,        // no YubiKey asked for
    WDK_ON  = 2,        // the word needs the YubiKey too (2: the value a
                        // bench build stored for this, so its record reads)
};

#define WDK_CRED_MIN 16
#define WDK_CRED_MAX 128   // FIDO_CRED_MAX; YubiKeys return 64

// What is kept about the owner's key. No secret: the key holds that, inside
// the credential id it handed out, which only it can open. The answer and the
// real signer's public key are each kept only as a salted hash, so the record
// proves a match without holding either.
typedef struct {
    uint8_t cred[WDK_CRED_MAX]; // the credential the key made at setup
    uint8_t cred_len;
    uint8_t hsalt[32];          // the salt the key answers for
    uint8_t salt[16];
    uint8_t answer_hash[32];    // SHA-256(salt || answer)
    uint8_t xsalt[16];
    uint8_t xpub_hash[32];      // SHA-256(xsalt || real signer's master xpub)
} kiss_duress_key_t;

// WDK_ON or WDK_OFF. A record that cannot be read reads as WDK_ON with no
// YubiKey able to match: it fails closed, to the decoy.
int kiss_duress_key_mode(void);

// The record. Returns 0 when one is set and readable.
int kiss_duress_key_get(kiss_duress_key_t *out);

// Persist mode and record together, in one commit. WDK_OFF clears both, and
// rec may then be NULL. Returns 0 only once the write is committed.
int kiss_duress_key_set(int mode, const kiss_duress_key_t *rec);

// Fill a record from the key's credential, its answer for hsalt, and the
// real signer's master xpub. The record's own salts come from rng.
int kiss_duress_key_make(kiss_duress_key_t *rec, const uint8_t *cred,
                         size_t cred_len, const uint8_t hsalt[32],
                         const uint8_t answer[32], const char *xpub,
                         void (*rng)(uint8_t *, size_t));

// Does this answer, or this master xpub, match the record? Constant time.
bool kiss_duress_key_answer_ok(const kiss_duress_key_t *rec,
                               const uint8_t answer[32]);
bool kiss_duress_key_xpub_ok(const kiss_duress_key_t *rec, const char *xpub);

// Set by the YubiKey watch while the game screen is up: true only after the
// plugged in key answered the stored salt correctly, false the moment
// it is gone. RAM only, never stored.
void kiss_duress_key_seen(bool matched);
bool kiss_duress_key_present(void);

#ifndef ESP_PLATFORM
// Host test seam: behave as though a record is stored that cannot be read.
void kiss_duress_key_sim_damage(void);
#endif
