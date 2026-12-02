// The YubiKey watch: everything that talks to the owner's YubiKey on the OTG
// port, on one task of its own, so the UI never waits on USB.
//
// Two jobs.
//
//   * While the game screen is up and a YubiKey is asked for
//     (kiss_duress_key_mode), notice the owner's YubiKey being plugged in,
//     ask it the stored salt (it blinks until touched), and tell kiss_duress
//     whether it matched. Unplugged, that is cleared at once. The owner plugs
//     in and touches before drawing, so the answer is known before the
//     drawing ends and both doors still open on the same beat.
//
//   * From the ways in screens: set a YubiKey up, check that the plugged in
//     one is the owner's, and remove it. The UI starts a step and polls
//     kiss_ykwatch_state() from a timer, the card worker's shape.
//
// Changing anything once a YubiKey is set needs proof first: that YubiKey
// plugged in and answering (kiss_ykwatch_check), or the passphrase backup
// (kiss_ykwatch_allow_by_xpub). The proof lasts until the signer locks
// (kiss_ykwatch_forget_proof). Enforced here, not by the screens.
//
// kiss_usbcard is single task, and so is this: the Satochip card worker runs
// only on a signer with no seed words stored, and a YubiKey is only ever set
// on one that has them, so the two never share the port.
#pragma once
#include <stdbool.h>
#include <stddef.h>

typedef enum {
    YW_IDLE,
    YW_LOOKING,     // waiting for a YubiKey to be plugged in
    YW_WORKING,     // talking to it
    YW_DONE,        // the step finished; detail says how
    YW_FAILED,      // detail = YW_E_*
} kiss_yw_state;

#define YW_E_NOT_YUBIKEY 1   // plugged in, but no FIDO2 part answers
#define YW_E_PIN         2   // the key wants its FIDO PIN for this
#define YW_E_GONE        3   // unplugged mid step
#define YW_E_NO_HMAC     4   // a FIDO2 key too old for hmac-secret
#define YW_E_TOUCH       5   // nobody touched it in time
#define YW_E_SAVE        6   // the record could not be stored
#define YW_E_PROOF       7   // a change asked for without proof
#define YW_E_USB         8   // the USB host would not start
#define YW_E_REPLY       9   // an answer that made no sense

// The game screen came up or went away. Starting does nothing when no
// YubiKey is asked for.
void kiss_ykwatch_game(bool shown);

// Set up the YubiKey that gets plugged in: it makes a credential (one
// touch) and answers a fresh salt (a second touch), and the record is saved
// with mode. Nothing is stored on the key. xpub is the real signer's master
// xpub (kiss_session_xpub). Needs proof when one is set.
void kiss_ykwatch_enrol(const char *xpub, int mode);

// Is the YubiKey that gets plugged in the owner's? YW_DONE with detail 1
// when it is (and proof is then held), 0 when it is not.
void kiss_ykwatch_check(void);

// The passphrase backup as proof: the master xpub its passphrase derives.
// true when it is the real signer's, and proof is then held.
bool kiss_ykwatch_allow_by_xpub(const char *xpub);

// Change the mode (WDK_ALONE or WDK_WITH_SWIPE). Needs proof. 0 when saved.
int kiss_ykwatch_set_mode(int mode);

// Turn it off: the record goes. The key never held anything of ours, so
// there is nothing to take off it. Needs proof.
void kiss_ykwatch_remove(void);

// Stop whatever step is running, back to YW_IDLE.
void kiss_ykwatch_cancel(void);

// The signer locked: proof ends with the session.
void kiss_ykwatch_forget_proof(void);

kiss_yw_state kiss_ykwatch_state(void);
int kiss_ykwatch_detail(void);

#ifdef SIMULATOR
// The simulator has no USB: its version moves only when a test seam says so.
void kiss_ykwatch_sim_set(kiss_yw_state st, int detail);
#endif
