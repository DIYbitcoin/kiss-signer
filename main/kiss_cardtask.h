// The card worker: everything that talks to the Satochip card runs on one
// task on CPU1, never on the UI task, because a single card operation takes
// from a tenth of a second to several seconds.
//
// The UI starts a step and polls kiss_cardtask_state() from a timer, the same
// shape the unlock's prep_task uses in main.c. While a card wallet is open
// the worker keeps checking that the card is still in the reader; pulling it
// out is reported as CT_REMOVED, and main.c locks the wallet when it sees it.
//
// The simulator has no reader: its version only moves between states when a
// test seam tells it to, so the walk can photograph every screen.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    CT_IDLE,
    CT_FIND_READER,   // waiting for a reader on the OTG port
    CT_FIND_CARD,     // a reader, no card in it yet
    CT_CONNECTING,    // a card: opening its applet and secure channel
    CT_NEED_PIN,      // waiting for the owner's PIN; detail = tries left
    CT_UNLOCKING,     // PIN sent: genuine check, then the keys; detail = keys read
    CT_READY,         // the card wallet is open; the UI opens the session;
                      // detail = CT_R_* bits
    CT_SIGNING,
    CT_SIGNED,        // detail = kiss_psbt_sign's result, length below
    CT_FAILED,        // detail = CT_E_*
    CT_REMOVED,       // the card left the reader while its wallet was open
    CT_LOADING,       // SeedKeeper: reading one entry's seed words
    CT_LOADED,        // detail = kiss_cardwallet_load_seed's result
} kiss_ct_state;

// Which applet the worker looks for. Satochip signs on the card; SeedKeeper
// only keeps seed words, which are read off it for one session.
#define CT_SATOCHIP   0
#define CT_SEEDKEEPER 1
void kiss_cardtask_set_kind(int kind);
int kiss_cardtask_kind(void);

#define CT_E_NOT_CCID     1   // something is plugged in, but not a card reader
#define CT_E_CARD         2   // the card would not talk
#define CT_E_NOT_SATOCHIP 3   // a card, but no Satochip on it
#define CT_E_BLANK        4   // a Satochip with no wallet set up yet
#define CT_E_BLOCKED      5   // PIN blocked
#define CT_E_NOT_GENUINE  6   // the genuine card check failed
#define CT_E_TWO_FA       8   // 2FA is on: it signs only with a second device
#define CT_E_GONE         9   // the card or reader went away mid step
#define CT_E_OTHER_CARD  10   // not the card this signer remembers; no PIN sent
#define CT_E_STORE_CARD  11   // a store-bought card: only DIY cards are used

// CT_READY's detail
#define CT_R_NEW  1           // no card remembered yet: the owner confirms it

// Start looking for a reader and a card. From CT_IDLE, CT_FAILED or
// CT_REMOVED; anything open is closed first.
void kiss_cardtask_begin(void);

// One PIN attempt, in CT_NEED_PIN. The PIN is copied and the copy wiped once
// the card has answered; the caller wipes its own.
void kiss_cardtask_pin(const char *pin, size_t len);

// Sign the loaded PSBT with the card, in CT_READY. out stays the worker's
// until the state leaves CT_SIGNING.
// False when refused (no confirmed card session, or the worker busy):
// then nothing was posted and there is no answer to wait for.
bool kiss_cardtask_sign(uint8_t *out, size_t cap);

// Stop: close the card wallet, power the card down, back to CT_IDLE. A
// signature in flight finishes first.
void kiss_cardtask_cancel(void);

// SeedKeeper, in CT_READY: the entries holding seed words this signer can
// read, and the owner's label for one (untrusted text).
int kiss_cardtask_seed_count(void);
const char *kiss_cardtask_seed_label(int i);

// SeedKeeper, in CT_READY: read entry i's seed words. They stay in the
// worker's own buffer; in CT_LOADED with detail 0, kiss_cardtask_take_words
// copies them out once and wipes that buffer (0 when it did). Cancel and
// begin wipe it too, so nothing written after a Back reaches the UI.
void kiss_cardtask_load(int i);
int kiss_cardtask_take_words(char *out, size_t cap);

// In CT_READY on a new card, after the owner confirmed it: remember it as
// this signer's card. 0 when saved.
int kiss_cardtask_remember(void);

// Forget the remembered card of the kind being looked for (the owner
// replaced theirs); the other kind's card stays. 0 when done.
int kiss_cardtask_forget_card(void);

kiss_ct_state kiss_cardtask_state(void);
int kiss_cardtask_detail(void);
size_t kiss_cardtask_signed_len(void);
// State, detail and signed length read together, as the worker wrote them.
void kiss_cardtask_result(kiss_ct_state *st, int *detail, size_t *len);

// Behind CT_E_NOT_CCID: which USB device was found. Shown on the refusal, so a
// photo of the screen says what was plugged in.
void kiss_cardtask_usb_id(unsigned *vid, unsigned *pid, unsigned *cls);

// True while the worker is in the middle of something the UI must not
// interrupt (the autolock waits for it).
bool kiss_cardtask_busy(void);

#ifdef SIMULATOR
void kiss_cardtask_sim_set(kiss_ct_state st, int detail);
// The simulator's SeedKeeper: the labels it lists, and the words a load
// hands out (NULL fails the load).
void kiss_cardtask_sim_seeds(const char *const *labels, int n, const char *words);
// The simulator's remembered card: whether one is set, and a one-shot
// failure of the next save.
bool kiss_cardtask_sim_remembered(void);
void kiss_cardtask_sim_fail_save(void);
#endif
