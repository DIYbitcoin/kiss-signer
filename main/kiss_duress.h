// Duress unlock: which signer the game's hidden gesture opens.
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
// try -- opens a real, working, funded signer with no prompt at all. The
// passphrase lives behind one extra stroke.
//
// Plain KISS ALWAYS opens the decoy once a gesture is configured. That is
// deliberate on two counts: a KISS-branded device where drawing KISS does
// nothing is more suspicious than one that opens a modest wallet, and nobody
// can be locked out by forgetting a stroke they chose months ago.
//
// There is exactly ONE configurable stroke, the owner's. An earlier version let
// them choose a second one for the decoy as well, which was redundant the
// moment plain KISS became a permanent way in: it offered six ways to reach
// something already reachable with no stroke at all, and cost a second secret
// to recall under stress.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The extra stroke drawn AFTER the word. Geometry only -- no recorded
// templates, nothing to match against, nothing that can drift out of tune with
// the hand that recorded it.
enum {
    WDG_NONE = 0,     // no gesture configured (or nothing recognized)
    WDG_UNDERLINE,    // wide flat stroke below the word
    WDG_OVERLINE,     // wide flat stroke above it
    WDG_STRIKE,       // wide flat stroke through the middle
    WDG_SLASH,        // one diagonal across the whole word
    WDG_CIRCLE,       // a loop around it (starts and ends together)
    WDG_CHECK,        // a tick: down-right, then up-right
    WDG_N
};

// ---- unlock routing ----
// Which signer a finished draw opens. Values match the legacy unlock_kind
// return, so main.c's caller does not have to be rewritten around them.
enum {
    WDR_NONE  = -1,   // not a word: fall through to the game
    WDR_DECOY =  0,   // open the spare now, no prompt
    WDR_REAL  =  1,   // ask for the passphrase
};

// word_ok: the drawing before the final stroke read as the opening word.
// stroke:  WDG_* for the final stroke, WDG_NONE when there was not one.
//
// Consults kiss_duress_real(), and the leak that once made that wrong is fixed
// a different way. The old leak was on the BARE WORD: a configured device
// opened the decoy, an unconfigured one showed a passphrase keyboard, so one
// gesture told an attacker which kind of device they held. The answer taken at
// the time was to make any stroke reach the passphrase everywhere, which
// removed the leak and also removed the feature -- the picker went on storing a
// choice nothing read.
//
// The bare word now opens the spare on EVERY device, configured or not, which
// closes that leak at its actual source. The stroke can then decide something
// without telling anyone anything: a wrong stroke lands exactly where no stroke
// lands.
//
// What it buys is small and worth stating honestly. Six shapes is ~2.6 bits and
// is worth nothing against someone holding the passphrase. The point is the
// observable: any-stroke handed a prober the passphrase keyboard with
// certainty, and this hands them the spare five times in six. The whole design
// rests on a passphrase field being a tell (see docs/security-plan.md), and the
// uniform rule produced that tell on demand.
//
// Pure, and in this file rather than in main.c, because main.c is not linked
// into any test binary (sim/build_test.sh takes eighteen sources from main/ and
// not that one). A routing rule kept there cannot be tested on the host at all,
// which is how the fork survived long enough to become an audit finding.
int kiss_duress_route(bool word_ok, int stroke);

// The configured stroke, WDG_NONE when unset. This is what kiss_duress_route
// compares against, so it is a secret again and not a display preference: never
// render it anywhere the spare session can reach, or a coerced owner hands over
// the answer by opening Settings.
int kiss_duress_real(void);

// Persist it. WDG_NONE turns the feature off. Returns 0 only once the write is
// committed; rejects an out-of-range id rather than storing something the
// classifier can never match.
int kiss_duress_set(int gesture);

// Forget the configuration (seed wipe). The key is deliberately absent from
// kiss_seed.c's KEEP_KEYS, so a whole-partition erase already takes it; this
// exists for the host builds and for an explicit reset.
void kiss_duress_forget(void);

// Classify one stroke against the bounding box of the KISS the user just drew.
// Returns a WDG_* id, or WDG_NONE when the stroke is not a deliberate modifier.
//
// Plain ints, not lv_point_t: the desktop test runner links this without LVGL,
// and a false positive here is the one failure that shows an attacker a
// passphrase prompt, so it has to be testable off-device.
int kiss_duress_classify(const int *xs, const int *ys, int n,
                           int bx0, int by0, int bx1, int by1);

// ---- free marks: a stroke with nothing underneath it ----------------------
//
// The six ids above are meaningful only RELATIVE TO A WORD. An underline, a
// strike and an overline are the same flat stroke and differ solely by where
// they sit in the word's box. Take the word away and those three collapse into
// one, so a mark drawn on its own has FOUR shapes, not six. Saying that in a
// separate enum rather than reusing WDG_* keeps the two ideas from being
// silently interchangeable: a WDG_UNDERLINE means "below the word", and there
// is no below when there is no word.
//
// This is what a custom way in is built from -- an ordered sequence of these,
// replacing KISS on a device whose owner chose their own. 4 shapes over 4
// positions is 256 sequences, and that is the right order of magnitude: this
// is a door, not a key. The passphrase is the key, and a wrong sequence opens
// nothing and says nothing, so there is no oracle to grind against.
enum {
    WDF_NONE = 0,
    WDF_LINE,     // one flat stroke
    WDF_SLASH,    // one diagonal
    WDF_CIRCLE,   // a closed loop
    WDF_CHECK,    // a tick: down-right to a vertex, then up-right past it
    WDF_N
};

// Classify ONE free mark. No bounding box, because there is nothing to measure
// against: scale comes from an absolute floor instead, since a mark drawn on
// the game screen either takes a deliberate amount of room or is a wobble.
//
// Same refusal discipline as the framed classifier: anything ambiguous returns
// WDF_NONE rather than the nearest guess.
int kiss_duress_classify_free(const int *xs, const int *ys, int n);

// Display name key for a free-mark id. Returns -1 if invalid.
int kiss_duress_free_label_key(int mark);

// ---- the word: what the owner draws to reach either signer ----------------
//
// KISS by default, and KISS is what a device that has never been changed
// answers to. An owner who sets their own word replaces it outright: KISS then
// opens nothing at all, which is the point. A locked device shows Fruit Island
// and the KISS branding only exists past the unlock, so a device that does not
// answer to the word has the honest cover story of not being a signer.
//
// The word is an ordered run of WDF_* marks. Four is what the UI offers; the
// storage takes up to WDW_MAX so a longer one costs no migration.
//
// This is NOT a key and must not be treated as one. The passphrase is the key.
// A wrong sequence opens nothing and reports nothing -- there is no counter, no
// lockout and no oracle -- so the sequence only has to be beyond casual, which
// 256 is. What it must be instead is REPRODUCIBLE: the owner has to draw it the
// same way on a cold morning, months later, or their coins are paper-only.
#define WDW_MAX 8

// How many marks the configured word has. 0 means none is set, so KISS stands.
int kiss_duress_word_len(void);

// Copy the configured word out. Returns its length (0 when unset); out may be
// NULL to ask only for the length.
int kiss_duress_word_get(uint8_t out[WDW_MAX]);

// Persist a word. n == 0 clears it and puts KISS back. Every mark must be a
// real WDF_* id. Returns 0 only once the write is committed.
int kiss_duress_word_set(const uint8_t *marks, int n);

// Does this run of marks BEGIN with the configured word? Returns the number of
// marks consumed (the word's length) on a match, 0 otherwise.
//
// Prefix rather than equality, because the mark AFTER the word is what picks
// the door -- exactly as one stroke after KISS does today. The caller compares
// what is left over, and kiss_duress_route still decides.
int kiss_duress_word_match(const uint8_t *marks, int n);

// Which signer a custom word opens. `marked` is whether a mark followed it;
// `stroke` is that mark read against the drawing's own box by
// kiss_duress_classify, WDG_NONE when it is no shape it knows. With no swipe
// chosen any mark reaches the passphrase, as it always has; with one chosen,
// only that swipe does, exactly as after KISS.
int kiss_duress_route_marked(bool word_ok, bool marked, int stroke);

// Display name key for a modifier id (an STR_* index from i18n_keys.h), so the
// picker and the confirm screens name them identically. Returns -1 if invalid.
int kiss_duress_label_key(int gesture);

// ---- the YubiKey: something the real signer can also ask for --------------
//
// An owner can make the real signer answer only while their own YubiKey is
// plugged in: either the YubiKey alone (draw the word, YubiKey in) or the
// swipe and the YubiKey together. Whatever is asked for and missing, the
// drawing lands on the decoy, on the same beat, and no screen ever mentions a
// YubiKey. Someone who learned the swipe, or forced the owner to draw it,
// still opens the decoy.
//
// This picks which signer opens; it encrypts nothing. The real signer's coins
// stay behind the passphrase exactly as before, so a lost YubiKey loses
// nothing: the passphrase backup removes it (kiss_duress_key_xpub_ok), and the
// seed words plus that backup restore everything anywhere.
//
// The check is made in BOTH routing functions above and nowhere else, so every
// way in (KISS, KISS plus a swipe, the owner's own word, the word plus a mark)
// passes through it. Clearing the swipe from the decoy (TURN THIS OFF) does not
// clear it.
enum {
    WDK_OFF = 0,        // no YubiKey asked for
    WDK_ALONE,          // the word with the YubiKey in opens the real signer
    WDK_WITH_SWIPE,     // the word, the swipe and the YubiKey
    WDK_N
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

// Which mode is set. A record that cannot be read while a mode is set reads
// as that mode with no YubiKey able to match: it fails closed, to the decoy.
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
