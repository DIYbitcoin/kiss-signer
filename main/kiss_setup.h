// Step 7: first-boot seed wizard. Runs when no seed is stored — NEW (camera
// entropy → words → prove backup) or RESTORE (type your words). On success the
// seed is persisted and done_cb fires (caller then runs the type-twice login).
#pragma once
#include <stdbool.h>
#include "lvgl.h"

void kiss_setup_open(lv_obj_t *parent, void (*done_cb)(void));
bool kiss_setup_active(void);
// The lock takes a wizard a session opened: screen gone, done callback
// dropped and never called, typed words wiped. A setup or a restore is left
// alone. See kiss_setup.c.
void kiss_setup_lock_close(void);
// True while a check a session opened (session_owned) is up.
bool kiss_setup_session_active(void);

// Verify an EXISTING backup: type the stored wallet's words from paper and the
// device confirms they match, without revealing them. Reuses the restore
// keypad; never stages or alters the seed. done_cb fires on exit. (Reached from
// the wallet's BACKUP screen, not first-boot.)
//
// `with_pass` adds the SECOND LEG: once the words match, the exact passphrase
// is asked for and must rederive the open keys' fingerprint. Without it the
// check proves the paper alone, which is half of what an owner needs -- the
// screen then prints a fingerprint the checked words cannot reproduce on
// their own. The setup rehearsal passes false because kiss_ui.c runs its own
// passphrase leg after its warning screen.
//
// `session_owned`: a screen of the OPEN SESSION opened it (Settings, or the
// check ADD A PASSPHRASE offers), so the lock takes it and it locks after five
// untouched minutes. False for first setup and for RECOVER, whose staged seed
// may be the last copy. Set only when the wizard is actually created.
void kiss_setup_open_verify(lv_obj_t *parent, void (*done_cb)(void),
                            bool with_pass, bool session_owned);

// True when the most recent open_verify(with_pass) also proved the passphrase:
// the typed words AND the passphrase together derive the open session's key.
bool kiss_setup_verify_full(void);

// Result of the most recently completed/cancelled open_verify flow. Reset to
// false each time verification opens; true only after every word matched, and
// for keys with no passphrase only when the typed words derive the open key.
bool kiss_setup_verify_succeeded(void);

// kiss_session_generation() when the most recent open_verify began. A caller
// that marks the paper checked does so only while this is still the session.
uint32_t kiss_setup_verify_generation(void);

// AMNESIC mode's per-session load. Nothing is stored on this device, so every
// power-on starts here: type the words, or open an encrypted backup. The
// mnemonic is staged in RAM only; done_cb then runs the NORMAL login (one
// passphrase), not the setup ritual. Also offers a way into the full wizard,
// otherwise an amnesic device could never make a fresh wallet.
void kiss_setup_open_load(lv_obj_t *parent, void (*done_cb)(void));

// SD storage is deliberately checked before the normal login. A configured
// SD wallet with its card removed is not a fresh device and must never fall
// through to setup. `kiss_setup_sd_status` verifies that the configured
// wallet file can be opened, wiping its temporary plaintext immediately.
// A nonzero result can be handed to the retry/recovery screen below.
int  kiss_setup_sd_status(void);
void kiss_setup_open_sd_missing(lv_obj_t *parent, int reason,
                                  void (*done_cb)(void));

// Feed captured entropy (device: camera page; sim: scripted). len 16 or 32.
// Advances the NEW flow to the word-reveal screen.
void kiss_setup_entropy(const uint8_t *entropy, unsigned len);

// The dice verdict (WD_Q_*) behind the next kiss_setup_entropy call, or 0.
// Set it before handing the entropy over; the funnel persists it and clears
// itself, so a path that does not call this records a clean seed.
void kiss_setup_entropy_note(int v);

// Whether the run that just finished LOADED words the owner already had,
// rather than making new ones. main.c reads it to choose which passphrase
// flow follows: an invented passphrase is typed twice, an existing one is
// typed once and checked against its fingerprint. Valid from the done
// callback until the next run starts.
bool kiss_setup_restoring(void);
// The words staged last were typed from a paper: not drawn, not a backup.
bool kiss_setup_typed_restore(void);

// Where the setup flow hands over once a Satochip card's keys are read: main.c
// opens the card session (kiss_session_open_card) and the home.
void kiss_setup_set_card_landing(void (*cb)(void));
// ...and once a SeedKeeper card's seed words are in RAM for this session
// (kiss_seed_open_temp): main.c asks for the passphrase.
void kiss_setup_set_seedcard_landing(void (*cb)(void));
