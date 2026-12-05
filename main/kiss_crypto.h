// KISS Signer crypto layer (libwally). Step 1: prove the crypto stack.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Runs the BIP39/BIP32 test vector (standard "abandon ... about" dev mnemonic,
// empty passphrase) through libwally and checks the master fingerprint.
// Returns 0 on pass; nonzero identifies the failing stage.
// out_fingerprint (optional, 4 bytes) receives the computed fingerprint.
int kiss_selftest(uint8_t out_fingerprint[4]);

// Re-signs the two golden vectors in boot_sign_vectors.h with the frozen rules
// (RFC6979 + low-R grinding for ECDSA, BIP340 with an explicit aux for Schnorr)
// and compares the exact bytes. Runs on the DEVICE, where secp256k1 uses the
// 32-bit field backend the host test suite never compiles. Ships in release:
// the key is a published test value, not a seed.
// Returns 0 on pass; nonzero identifies the failing stage.
int kiss_sign_selftest(void);

#ifndef KISS_RELEASE
// Fault injection, non-release only: make kiss_sign_selftest report stage 99
// so the suite can prove kiss_psbt_sign actually refuses. Same reasoning as
// OVERLAPCHECK_SELFTEST -- a gate nobody has watched fire is not a gate.
void kiss_sign_selftest_force_fail(int on);
#endif

// Master fingerprint of the DEV seed with the given BIP39 passphrase
// (NULL/empty = no passphrase). Returns 0 on success.
// The fruitsim build provides a fake stub (no libwally on the sim).
int kiss_fingerprint(const char *passphrase, uint8_t out_fingerprint[4]);

// ---- seed entropy mixing ----
// out = SHA256(a || b): combine two independent 32-byte entropy sources so
// neither can weaken the seed below the strength of the other. Used at seed
// creation: a = SHA256 of the camera frame, b = hardware TRNG bytes.
int kiss_entropy_mix(const uint8_t a[32], const uint8_t b[32], uint8_t out[32]);

// Flat three-input fold: out = SHA256(a || b || c). Camera, chip TRNG, taps —
// in that order, matching the source numbers the setup screens show. Flat
// rather than nested mix() calls so the one question that matters (what went
// into this seed) is answerable by reading one line.
int kiss_entropy_mix3(const uint8_t a[32], const uint8_t b[32],
                        const uint8_t c[32], uint8_t out[32]);

// Flat four-input fold: out = SHA256(a || b || c || d). The seed's own fold:
// camera, chip TRNG, taps, timing jitter. The first three are the sources the
// owner can see and influence and the setup screens number them; the fourth is
// below that story deliberately (see the tap_done_cb comment in kiss_setup.c),
// folded because it is the one physical source on this board that does not run
// through the circuit esp_random does. mix3 is still the fold used when the
// lens is dead -- jitter takes the camera's slot there, so it is folded exactly
// once either way and a zero leg is never folded at all.
int kiss_entropy_mix4(const uint8_t a[32], const uint8_t b[32],
                        const uint8_t c[32], const uint8_t d[32],
                        uint8_t out[32]);

// The receipt tag for ONE leg of the fold: the first two bytes of
// SHA256("kiss-receipt" || leg). The setup screen shows one per source after
// the seed is made, so an owner can see each leg changed since last time.
//
// Its own hash, not a slice of the leg or of the seed: two bytes of the leg
// itself would be two bytes of key material on the glass, and the prefix
// keeps the tag from ever equalling a digest anything else on the device
// computes. Two equal legs still give two equal tags, which is the point --
// a chip returning constants shows the same tag every run.
int kiss_entropy_tag(const uint8_t leg[32], uint8_t tag[2]);

// ---- hardware entropy source ----
// The chip's RNG only emits TRUE random numbers while a physical noise source
// is feeding it, and on this board none of the ways that happens by accident
// apply. There is no radio to switch one on (enforced at link time), the P4
// revision this firmware targets predates the dedicated TRNG block, and the
// second stage bootloader turns the SAR ADC source OFF on its way out —
// "Disabling RNG early entropy source" is the last thing it logs. Espressif's
// own word for what esp_random returns in that state is "pseudo-random".
//
// It still returns bytes. It still reports success. That is the whole hazard:
// it is the shape of bug that reached Coldcard through random.bytes(), where
// the call ran, the numbers looked fine, and the source behind them was not
// the one anybody believed it was. No statistical check finds this, because a
// decent PRNG passes them all. Only provenance answers it.
//
// So the app switches the source on itself, once, and leaves it on. It clashes
// with only the ADC and the radio, and this firmware uses neither.
//
// The release build holds the linker map to this. tools/check_rng_provenance.py
// fails the build if esp_fill_random or bootloader_random_enable resolve to
// anything but Espressif's own objects, if the seed path stops referencing
// them, or if anything in main/ references the disable. It reads the map's
// cross reference table, so it can say which object a call lands in and not
// whether the call ran; that half is what kiss_trng_live latches.
void kiss_trng_start(void);

// False until kiss_trng_start has run. Key material with no second source
// folded into it MUST refuse to be generated while this is false, rather than
// quietly handing back a weak key that every later check will call valid.
bool kiss_trng_live(void);

// n bytes of the same stream esp_fill_random hands key material, for the
// randomness audit (kiss_rngaudit.c) and for kiss_setup.c's second tap source.
// Conditioned output: a spread test on it can catch a stuck or biased chip,
// never a swapped source -- see above. The UI sim links a deterministic stub
// over this (sim_main.c).
//
// It always fills n bytes or does not return. There is no error to check and
// no partial fill to notice: on the host a missing /dev/urandom aborts rather
// than pad the tail, because the padding was deterministic and this signature
// has no way to say so. kiss_crypto.c carries the account.
void kiss_trng_fill(uint8_t *out, size_t n);

// ---- timing jitter ----
// A second source for the key that cannot have the camera or the taps folded
// into it. The seed gets three sources because the owner is standing there
// supplying two of them; the SD device key is minted the first time a card is
// written, long after those screens wiped their material, so at that moment
// the chip is the only thing in the room.
//
// This reads the CPU cycle counter either side of a system timer read, a few
// hundred times over. The two clocks are not driven from the same place, so
// the width of that gap moves with cache, bus contention and interrupt
// arrival rather than with anything the caller sets. It is the one physical
// source on this board that does not run through the circuit esp_random does,
// which is the whole reason it is worth folding: the failure being defended
// against is that circuit being off, and a source sharing it would go down
// with it.
//
// No bit count is claimed, and none should be. Measuring jitter honestly means
// measuring it on the hardware in hand, and a number printed next to it would
// be exactly the unprovable quality score the tap screen refuses to show. It
// is folded, not trusted: SHA256(chip || jitter) cannot be weaker than the
// chip alone, and it stops a chip returning constants from picking the key by
// itself. Returns 0 on success.
int kiss_jitter(uint8_t out[32]);

// Blind both secp256k1 contexts (libwally's and kiss_sp's) against power and
// timing analysis. Call once per session open. Signatures are unchanged --
// blinding touches the internal scalar representation, not the output.
// Returns 0 on success.
int kiss_secp_randomize(void);

// ---- network (mainnet / testnet / signet) ----
// Affects derivation coin type (84h/0h vs 84h/1h), address hrp (bc/tb) and the
// descriptor xpub/tpub serialization. The master key itself is network-free,
// so this can be flipped any time — no session re-open needed. Default mainnet.
// The factory-fresh default. Testnet, deliberately: a signer that boots into
// mainnet invites the first experiment to be made with real coins, and every
// flow the owner must learn -- pairing, receiving, signing -- is identical on
// the network where a mistake costs nothing. A device that has ever picked a
// network keeps its choice (the setting is in NVS and survives erase).
#define KISS_NET_DEFAULT_TESTNET 1
// The three names a coordinator prints. SIGNET is a LABEL and nothing else:
// signet, testnet3 and testnet4 share coin type 1h, the tb hrp, tpub/vpub and
// the tsp silent-payment prefix, so a signer with no node cannot tell them
// apart -- the difference between them is consensus, which is the
// coordinator's problem. Every derivation, address and export path therefore
// takes kiss_testnet(), which is 1 on both test networks, and none of them may
// take kiss_network().
enum { KISS_NET_MAIN = 0, KISS_NET_TESTNET = 1, KISS_NET_SIGNET = 2 };
void kiss_set_network(int net);
int kiss_testnet(void);
// KISS_NET_*: what the badge, the settings row and the sign summary SAY. Never
// a derivation input.
int kiss_network(void);
// "MAINNET" / "TESTNET" / "SIGNET". Untranslated on purpose -- these are the
// names every coordinator shows, and a reader is matching them against one.
const char *kiss_net_name(void);
// The same three names by value, for the chooser, which has to write all of
// them at once. One home for the literals.
const char *kiss_net_name_of(int net);

// ---- address script type ----
// Native segwit (bc1..., BIP84) is the default. Nested segwit (3..., BIP49)
// and legacy (1..., BIP44) exist for older exchanges/wallets. Each is a
// separate account (different derivation purpose), so switching gives a
// different set of addresses from the same seed + passphrase.
enum { WSCRIPT_NATIVE = 0, WSCRIPT_NESTED = 1, WSCRIPT_LEGACY = 2 };
void kiss_set_script(int script);
int kiss_script(void);

// ---- step 4: wallet session ----
// The passphrase itself is wiped at login (deniability); what survives, in RAM
// only, is the derived master key — opened at unlock, wiped again at wallet lock.
// All of these return 0 on success; the sim build stubs them (no libwally).
#include <stddef.h>
int kiss_session_open(const char *passphrase);
// Transactional replacement: derive beside the current session, then publish
// only after kiss_seed_commit succeeds.
int kiss_session_prepare(const char *passphrase);
int kiss_session_activate_prepared(void);
void kiss_session_discard_prepared(void);
void kiss_session_close(void);
// 1 while the OPEN session is the one an empty passphrase derives -- the decoy
// signer. Screens that would reveal a second signer exists (the unlock-stroke
// settings) must be absent, not disabled, whenever this is true.
int kiss_session_decoy(void);
// Open a session on the Satochip card kiss_cardwallet_unlock just opened. The
// keys stay on the card: kiss_session_master() is NULL for the whole session,
// so every path that needs a private key refuses, and addresses, descriptors
// and exports come from the account keys the card handed out. Closed by
// kiss_session_close like any other. 0 on success.
int kiss_session_open_card(void);
// 1 while the open session's keys are on a card.
int kiss_session_card(void);
// Master fingerprint of the OPEN session, taken from the key already in RAM.
// kiss_fingerprint derives from the stored seed and costs a full PBKDF2; this
// costs a hash, and returns the same four bytes whenever a session is open
// because it is the same master key. 0 on success, non-zero with no session.
int kiss_session_fingerprint(uint8_t out[4]);
// The same four bytes for the key kiss_session_prepare derived BESIDE the open
// one. This is what lets a passphrase be CHECKED without being committed: the
// backup rehearsal prepares, reads this, discards, and compares -- so a wrong
// answer cannot leave the device holding different keys than it started with.
// 0 on success, non-zero with nothing prepared.
int kiss_session_prepared_fingerprint(uint8_t out[4]);
// The master public key, as an xpub string, of the OPEN session and of the
// key kiss_session_prepare derived beside it. The YubiKey way in keeps a
// salted hash of the real signer's one, so a passphrase can later prove it is
// that signer's without the passphrase ever being stored. Mainnet version
// bytes whatever the network, because this is an identity, not an export.
// 0 on success; non-zero with no such key (a card session has none).
int kiss_session_xpub(char *out, size_t out_len);
int kiss_session_prepared_xpub(char *out, size_t out_len);
// Is this the passphrase of the keys that are open, and which seed is it for?
// One read of the stored seed answers both, so the two answers can not be
// about two different seeds (a card can hand over one backup now and another
// a moment later). 0 = the passphrase derives the open session's WHOLE key,
// public key and chain code, not the four byte fingerprint two passphrases
// can share; seed_fp_out is then the fingerprint of that same seed with no
// passphrase. Non-zero otherwise, seed_fp_out zeroed: an empty passphrase, no
// session, a card session, another key. The open session is not touched.
int kiss_session_passphrase_check(const char *passphrase,
                                  uint8_t seed_fp_out[4]);
// Do these typed seed words, with this passphrase (NULL or "" for none),
// derive the open session's WHOLE key, public key and chain code? 0 = yes.
// Non-zero otherwise: no session, a card session, no words, another key.
// Nothing is read from storage, because a card can hold an older wallet file
// this signer sealed, and the open session is not touched.
int kiss_session_words_check(const char *mnemonic, const char *passphrase);
// 1 while a session is open (seed or card), 0 when locked.
int kiss_session_live(void);
// BIP84 mainnet address at m/84h/0h/0h/<change>/<index> (native segwit, bc1q...)
int kiss_session_address(int change, uint32_t index, char *out, size_t out_len);

enum {
    WADDR_INVALID = 0,
    WADDR_CURRENT_NETWORK = 1,
    WADDR_WRONG_NETWORK = 2,
};
// Syntax/checksum + network validation for standard Bitcoin and BIP352
// addresses. It does not answer ownership; Receive > Verify does that by
// deriving and comparing this wallet's addresses.
int kiss_address_validate(const char *addr);

// BIP352 silent-payment receive address (sp1/tsp1) for the current network.
// Static/reusable by design. Returns 0 on success.
int kiss_session_sp_address(char *out, size_t out_len);
// Watch-only SCAN-KEY export: "sp([<fp>/352h/<coin>h/0h]spscan1<...>)" (BIP-392).
// Exposes the scan PRIVATE key so a coordinator can detect payments to this
// wallet's silent-payment address; it still cannot spend. Returns 0 on success.
int kiss_session_sp_scan_export(char *out, size_t out_len);
// Watch-only export: "wpkh([<fp>/84h/0h/0h]<xpub>/<0;1>/*)" for Sparrow etc.
int kiss_session_descriptor(char *out, size_t out_len);
// BlueWallet-flavored export: "[<fp>/84'/0'/0']<zpub>" — key origin + SLIP-132
// prefix (zpub/ypub per script type; vpub/upub on testnet; legacy stays xpub).
// BlueWallet doesn't read descriptor strings; it reads exactly this.
int kiss_session_bw_export(char *out, size_t out_len);

// INTERNAL — signing modules (kiss_psbt.c, kiss_msgsign.c) only. The session's bip32 master,
// or NULL when locked. Never expose beyond the crypto layer.
struct ext_key;
const struct ext_key *kiss_session_master(void);
// A number that changes whenever a session starts or ends. Something approved
// in one session (an ecash review) records it and refuses to act once it has
// moved, even if the same seed was opened again in between.
uint32_t kiss_session_generation(void);
