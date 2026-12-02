// The wallet on a Satochip card, as this signer sees it: public keys read
// once at unlock, and signatures asked for one at a time. No private key and
// no seed ever comes into this device.
//
// The session runs: connect (select the applet, open the secure channel),
// PIN (one attempt; on success the genuine card check runs and the public
// keys are read), then signing until close. Every call blocks on the card, so
// the device runs them on a worker task, never on the UI task.
//
// What is read at unlock: the master public key (its fingerprint names the
// wallet) and, for purposes 44, 49 and 84 on mainnet and on the test coin,
// the account key m/purpose'/coin'/0' with its parent's fingerprint, so
// addresses, descriptors and exports serialize exactly as a wallet that held
// the seed would. Thirteen derivations on the card, once.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <wally_bip32.h>

#include "kiss_satocard.h"

// Select the Satochip applet and open the channel. On SC_OK *pin_tries says
// how many PIN attempts the card has left.
//
// The signer remembers one card: its authentikey, saved the first time a
// card is used. When one is remembered, the card must have signed this
// channel's setup with that key, checked here before any PIN is asked for;
// any other card, or a reader in the middle, is SC_ERR_OTHER_CARD.
int kiss_cardwallet_connect(kiss_sc_xfer_fn xfer, void *ctx, kiss_sc_rng_fn rng,
                            int *pin_tries);

// The same for either applet. A SeedKeeper session holds no wallet: after
// the unlock it only lists the seed words the card keeps and hands one out
// (kiss_cardwallet_load_seed); signing, keys and the fingerprint refuse. The
// remembered card and the DIY only rule apply to both, each applet with a
// remembered key of its own.
int kiss_cardwallet_connect_as(kiss_sc_applet applet, kiss_sc_xfer_fn xfer,
                               void *ctx, kiss_sc_rng_fn rng, int *pin_tries);

// One PIN attempt, then the genuine card check and the public keys. SC_OK
// means the card wallet is open. SC_ERR_PIN fills *tries_left; on every
// failure after the PIN itself the card is closed and must be reconnected.
// progress, when given, is told how many of the thirteen keys are read.
int kiss_cardwallet_unlock(const char *pin, size_t pin_len, int *tries_left,
                           void (*progress)(int done, int total));

// A Satochip wallet is open (signing, keys). Never true for SeedKeeper.
bool kiss_cardwallet_active(void);

// A SeedKeeper card is open: its readable seed entries are listed.
bool kiss_cardwallet_seedcard(void);
// How many entries hold seed words this signer can read, and the owner's
// label for one (untrusted text, printable ASCII). 0 / NULL otherwise.
int kiss_cardwallet_seed_count(void);
const char *kiss_cardwallet_seed_label(int i);
// Export entry i as seed words into words (cleared on failure). The entry's
// stored passphrase is dropped: the owner types theirs at unlock.
int kiss_cardwallet_load_seed(int i, char *words, size_t cap);

// After connect: the card has 2FA on, so it signs only with a second device's
// approval, which an offline signer can never give. Refuse before the PIN.
bool kiss_cardwallet_needs_2fa(void);

// True once the wallet is open on a DIY card: one with no maker's
// certificate, which the genuine check could only bind to its channel.
bool kiss_cardwallet_diy(void);

// True once the wallet is open on a card this signer has not remembered
// yet: no card was remembered. The owner confirms it before it is used.
bool kiss_cardwallet_is_new(void);

// Remember the open card as this signer's card. Only for a new card with
// the wallet open; 0 when saved.
int kiss_cardwallet_remember(void);

// Forget the remembered cards of both applets, so the next card is taken as
// new: the full wipe's path (FORGET OLD CARD uses _forget_card_as). 0 when nothing is remembered
// afterwards. The full wipe takes it too.
int kiss_cardwallet_forget_card(void);
// FORGET OLD CARD: only the card of that kind; the other kind's stays.
int kiss_cardwallet_forget_card_as(kiss_sc_applet a);

#ifndef ESP_PLATFORM
// Host tests: the next save of the remembered card fails once; whether a
// card is remembered.
void kiss_cardwallet_test_fail_save(void);
// The next reads of the remembered card fail, as an NVS error would.
void kiss_cardwallet_test_fail_read(bool on);
bool kiss_cardwallet_test_remembered(void);
bool kiss_cardwallet_test_remembered_as(kiss_sc_applet a);
#endif

// The wallet's master fingerprint.
int kiss_cardwallet_fingerprint(uint8_t out[4]);

// The account key m/purpose'/coin'/0' as a public ext_key (version MAIN or
// TEST public, parent fingerprint set). NULL if not read.
const struct ext_key *kiss_cardwallet_account(uint32_t purpose, bool testnet);

// Sign hash32 with the key at path (m/... in full, depth entries). The
// signature is low-S DER, already verified against that key.
int kiss_cardwallet_sign(const uint32_t *path, int depth, const uint8_t hash32[32],
                         uint8_t *der, size_t *der_len);

// End the card session: keys, channel, everything cached. Safe to call twice.
void kiss_cardwallet_close(void);
