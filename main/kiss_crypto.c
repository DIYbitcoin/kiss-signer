// KISS Signer crypto layer — step 1: libwally in the build + test vectors.
// No hand-rolled crypto: everything below is libwally calls.
#include "kiss_crypto.h"
#include "kiss_sp.h"
#include "kiss_psbt.h"   // kiss_psbt_free: a lock drops the loaded transaction

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <wally_core.h>
#include <wally_bip39.h>
#include <wally_bip32.h>
#include <wally_address.h>
#include <wally_crypto.h>

#include "kiss_seed.h"
#include "kiss_cardwallet.h"
#include "boot_sign_vectors.h"   // golden bytes kiss_sign_selftest re-signs

#ifdef ESP_PLATFORM
#include "esp_random.h"          // esp_fill_random: no longer pulled in by esp_system.h
#include "bootloader_random.h"   // bootloader_random_enable: see kiss_crypto.h
#include "esp_cpu.h"             // esp_cpu_get_cycle_count: the jitter source
#include "esp_timer.h"           // esp_timer_get_time: the clock it is read against
#else
#include <stdlib.h>        // abort: kiss_trng_fill refuses rather than fake it
#include <time.h>
#endif

// Standard BIP39 test vector — ONLY the boot selftest uses it now; the live
// wallet derives from the seed the user stored (kiss_seed.c). Steps 3-6
// shipped on this as "the dev seed"; step 7 retired it from the hot path.
#ifndef KISS_RELEASE   // release builds carry NO dev seed material at all
static const char *DEV_MNEMONIC =
    "abandon abandon abandon abandon abandon abandon "
    "abandon abandon abandon abandon abandon about";

// Master fingerprint of DEV_MNEMONIC with an empty passphrase.
static const uint8_t EXPECTED_FP[4] = {0x73, 0xC5, 0xDA, 0x0A};
#endif

static int fingerprint_of(const char *passphrase, uint8_t out[4])
{
    if (wally_init(0) != WALLY_OK)
        return 1;

    char words[WSEED_MAX_MNEMONIC];
    if (kiss_seed_load(words, sizeof words) != 0)
        return 2;                          // no seed on this device yet

    // single exit below: seed/master are wiped on EVERY path, not just success
    uint8_t seed[BIP39_SEED_LEN_512];
    size_t seed_len = 0;
    struct ext_key master = {0};
    uint8_t fp[BIP32_KEY_FINGERPRINT_LEN];
    int rc = 0;

    int mrc = bip39_mnemonic_to_seed(words, passphrase, seed, sizeof(seed), &seed_len);
    wally_bzero(words, sizeof words);
    if (mrc != WALLY_OK || seed_len != sizeof(seed))
        rc = 3;
    else if (bip32_key_from_seed(seed, sizeof(seed), BIP32_VER_MAIN_PRIVATE, 0, &master) != WALLY_OK)
        rc = 4;
    else if (bip32_key_get_fingerprint(&master, fp, sizeof(fp)) != WALLY_OK)
        rc = 5;

    if (rc == 0 && out)
        memcpy(out, fp, 4);

    wally_bzero(seed, sizeof(seed));
    wally_bzero(&master, sizeof(master));
    return rc;
}

int kiss_entropy_mix(const uint8_t a[32], const uint8_t b[32], uint8_t out[32])
{
    if (!a || !b || !out)
        return -1;
    uint8_t cat[64];
    memcpy(cat, a, 32);
    memcpy(cat + 32, b, 32);
    int rc = wally_sha256(cat, sizeof cat, out, 32) == WALLY_OK ? 0 : -1;
    wally_bzero(cat, sizeof cat);
    return rc;
}

int kiss_entropy_mix3(const uint8_t a[32], const uint8_t b[32],
                        const uint8_t c[32], uint8_t out[32])
{
    if (!a || !b || !c || !out)
        return -1;
    uint8_t cat[96];
    memcpy(cat, a, 32);
    memcpy(cat + 32, b, 32);
    memcpy(cat + 64, c, 32);
    int rc = wally_sha256(cat, sizeof cat, out, 32) == WALLY_OK ? 0 : -1;
    wally_bzero(cat, sizeof cat);
    return rc;
}

int kiss_entropy_mix4(const uint8_t a[32], const uint8_t b[32],
                        const uint8_t c[32], const uint8_t d[32],
                        uint8_t out[32])
{
    if (!a || !b || !c || !d || !out)
        return -1;
    uint8_t cat[128];
    memcpy(cat, a, 32);
    memcpy(cat + 32, b, 32);
    memcpy(cat + 64, c, 32);
    memcpy(cat + 96, d, 32);
    int rc = wally_sha256(cat, sizeof cat, out, 32) == WALLY_OK ? 0 : -1;
    wally_bzero(cat, sizeof cat);
    return rc;
}

int kiss_entropy_tag(const uint8_t leg[32], uint8_t tag[2])
{
    if (!leg || !tag)
        return -1;
    static const char pre[] = "kiss-receipt";
    uint8_t cat[sizeof pre - 1 + 32], h[32];
    memcpy(cat, pre, sizeof pre - 1);
    memcpy(cat + sizeof pre - 1, leg, 32);
    int rc = wally_sha256(cat, sizeof cat, h, sizeof h) == WALLY_OK ? 0 : -1;
    if (rc == 0)
        memcpy(tag, h, 2);
    wally_bzero(cat, sizeof cat);
    wally_bzero(h, sizeof h);
    return rc;
}

// ---- hardware entropy source ----
// Why the chip does not already have this on, and why no test would notice:
// see the block comment in kiss_crypto.h. Enabled once and never disabled,
// because disabling is only required before the ADC or the radio and this
// firmware has neither.
static bool s_trng_live;

void kiss_trng_start(void)
{
#ifdef ESP_PLATFORM
    bootloader_random_enable();
#endif
    // On the host build the callers reach /dev/urandom, which needs no switch.
    s_trng_live = true;
}

bool kiss_trng_live(void) { return s_trng_live; }

// The randomness audit's tap into the same stream esp_fill_random gives key
// material. On the host (kisstest) it reads /dev/urandom, which is the same
// "already conditioned" shape; the UI sim links its own deterministic stub in
// sim_main.c instead, so the walk photographs one histogram forever.
//
// A failed open or a short read used to be topped up with
// (i * 2654435761u >> 24) -- a counter with its bits stirred. That is
// deterministic, identical on every run, and passes the spread test the audit
// screen draws, so nothing downstream could tell it from entropy. This
// function returns void, so it could not report either.
//
// It is not only the audit that reads it: kiss_setup.c's tap_fill_trng is the
// second entropy source for a SEED, and its comment says the interactive
// simulator links this branch on purpose. So a host with no /dev/urandom -- a
// chroot, a container with no /dev mounted -- built key material out of a
// counter, silently.
//
// Refusing is the fix, and it gives up nothing: the device compiles this
// branch out, the walk links sim_main.c's stub over it, and the two host
// builds left are kisstest and Emscripten, where /dev/urandom is
// crypto.getRandomValues. The sibling reader in kiss_kef_crypto.c already
// returns -1 on these same two failures; this one has no return value to give,
// and a weak key is worse than a stopped process.
void kiss_trng_fill(uint8_t *out, size_t n)
{
#ifdef ESP_PLATFORM
    esp_fill_random(out, n);
#else
    FILE *f = fopen("/dev/urandom", "rb");
    size_t got = f ? fread(out, 1, n, f) : 0;
    if (f) fclose(f);
    if (got != n) abort();
#endif
}

// ---- timing jitter ----
// Why this exists and what is and is not claimed for it: kiss_crypto.h.
//
// The host halves are not a simulation of the device ones. On the host the
// only caller reaches /dev/urandom, so the fold there is belt and braces and
// the coarser clock costs nothing; the point of building it on both is that
// the fold is one code path, exercised by kisstest rather than only ever
// running on hardware no test can reach.
#ifdef ESP_PLATFORM
static uint32_t wj_cycles(void) { return (uint32_t)esp_cpu_get_cycle_count(); }
static uint64_t wj_clock(void)  { return (uint64_t)esp_timer_get_time(); }
#else
static uint32_t wj_cycles(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)ts.tv_nsec;
}
static uint64_t wj_clock(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
#endif

// Chained rather than accumulated into one buffer, exactly as kiss_tapent.c
// folds a tap: the working set stays 48 bytes on a task stack instead of a
// kilobyte, and hashing inside the loop feeds its own variable cost back into
// the next round's gap.
#define WJ_ROUNDS 256

int kiss_jitter(uint8_t out[32])
{
    if (!out)
        return -1;
    uint8_t chain[32] = {0};
    uint8_t cat[48];
    int rc = 0;
    for (unsigned i = 0; i < WJ_ROUNDS && rc == 0; i++) {
        uint32_t c0 = wj_cycles();
        uint64_t t  = wj_clock();
        uint32_t d  = wj_cycles() - c0;   // the gap: this is the entropy
        // 16 bytes: cycles || clock || gap, little-endian, the same record
        // shape a tap folds so one reader can check both.
        memcpy(cat, chain, 32);
        for (int k = 0; k < 4; k++) cat[32 + k] = (uint8_t)(c0 >> (8 * k));
        for (int k = 0; k < 8; k++) cat[36 + k] = (uint8_t)(t  >> (8 * k));
        for (int k = 0; k < 4; k++) cat[44 + k] = (uint8_t)(d  >> (8 * k));
        rc = wally_sha256(cat, sizeof cat, chain, 32) == WALLY_OK ? 0 : -1;
    }
    if (rc == 0)
        memcpy(out, chain, 32);
    wally_bzero(cat, sizeof cat);
    wally_bzero(chain, sizeof chain);
    return rc;
}

// ---- side-channel blinding ----
// secp256k1 can multiply the secret by a random scalar and divide it back out,
// so a power or timing trace of a signature stops being a function of the key
// alone. It is one call per context and the library asks for it in writing;
// neither context here had ever had it.
//
// TWO contexts, because there are two: libwally's global one does the ECDSA and
// BIP340 signing for ordinary inputs, and kiss_sp.c builds a separate one for
// silent payments. Blinding one and not the other would leave every SP
// signature unprotected while looking done.
//
// Seeded from kiss_jitter, which works on the device and the host alike, XORed
// with the chip TRNG where that is actually running. A blind does not need to
// be as good as key material -- a weak one is no worse than the nothing that
// was there before -- but it must never be a constant, which is why a failed
// fold is a failure and not a zeroed seed.
//
// Determinism is untouched: blinding changes the internal scalar
// representation, never the RFC6979 nonce or the signature bytes. kisstest
// signs either side of a re-randomize and compares.
int kiss_secp_randomize(void)
{
    uint8_t seed[32], sp_seed[32], tag[33];
    int rc = -1;

    if (kiss_jitter(seed) != 0)
        return -1;
#ifdef ESP_PLATFORM
    if (kiss_trng_live()) {
        uint8_t t[32];
        esp_fill_random(t, sizeof t);
        for (size_t i = 0; i < sizeof seed; i++)
            seed[i] ^= t[i];
        wally_bzero(t, sizeof t);
    }
#endif
    // A separate blind per context out of one fold. Sharing the value would not
    // be a weakness; splitting it costs one hash.
    memcpy(tag, seed, 32);
    tag[32] = 0x01;
    if (wally_sha256(tag, sizeof tag, sp_seed, sizeof sp_seed) == WALLY_OK &&
        wally_secp_randomize(seed, sizeof seed) == WALLY_OK &&
        sp_ctx_randomize(sp_seed) == 0)
        rc = 0;

    wally_bzero(tag, sizeof tag);
    wally_bzero(seed, sizeof seed);
    wally_bzero(sp_seed, sizeof sp_seed);
    return rc;
}

int kiss_fingerprint(const char *passphrase, uint8_t out_fingerprint[4])
{
    if (passphrase && !passphrase[0])
        passphrase = NULL;                 // empty = no passphrase (BIP39)
    return fingerprint_of(passphrase, out_fingerprint);
}

// ---- step 4: wallet session (master key in RAM between unlock and lock) ----
static struct ext_key s_master;
static bool s_session;
static uint32_t s_session_gen;   // see kiss_session_generation
static struct ext_key s_prepared_master;
static bool s_prepared_session;
static bool s_prepared_decoy;
// Was this session opened with NO passphrase? That is the decoy signer (see
// kiss_duress.h), and the UI keys off it: the screen that configures the
// unlock strokes must not exist inside a decoy session, or the decoy proves a
// second signer is configurable.
static bool s_session_decoy;
// The open session's keys are on a Satochip card (kiss_cardwallet.h): s_master
// stays zero, kiss_session_master() answers NULL so every path that needs a
// private key refuses, and the public ones read the card's account keys.
static bool s_session_card;

static void account_forget(void);   // defined with the account-key cache below

void kiss_session_discard_prepared(void)
{
    wally_bzero(&s_prepared_master, sizeof s_prepared_master);
    s_prepared_session = false;
    s_prepared_decoy = false;
}

int kiss_session_prepare(const char *passphrase)
{
    if (passphrase && !passphrase[0])
        passphrase = NULL;
    if (wally_init(0) != WALLY_OK)
        return 1;
    kiss_session_discard_prepared();
    char words[WSEED_MAX_MNEMONIC];
    if (kiss_seed_load(words, sizeof words) != 0)
        return 2;                          // no seed stored: wizard first
    uint8_t seed[BIP39_SEED_LEN_512];
    size_t seed_len = 0;
    int mrc = bip39_mnemonic_to_seed(words, passphrase, seed, sizeof(seed), &seed_len);
    wally_bzero(words, sizeof words);
    int rc = 0;
    if (mrc != WALLY_OK || seed_len != sizeof(seed))
        rc = 3;
    else if (bip32_key_from_seed(seed, sizeof(seed), BIP32_VER_MAIN_PRIVATE, 0,
                                &s_prepared_master) != WALLY_OK)
        rc = 4;
    wally_bzero(seed, sizeof(seed));       // wiped on every path, incl. BIP39 failure
    if (rc != 0) {
        kiss_session_discard_prepared();
        return rc;
    }
    s_prepared_session = true;
    s_prepared_decoy = (passphrase == NULL);
    return 0;
}

int kiss_session_activate_prepared(void)
{
    if (!s_prepared_session)
        return 1;
    wally_bzero(&s_master, sizeof s_master);
    account_forget();                     // never serve the last wallet's account
    memcpy(&s_master, &s_prepared_master, sizeof s_master);
    // Fresh blinding for the key that just came into RAM: a new secret is
    // exactly when the scalar the traces would be measuring changes. Not fatal
    // if it fails -- refusing an unlock because a hash failed would trade a
    // hardening measure for a lockout -- and it cannot fail without wally_sha256
    // failing first, which nothing else in this file survives either.
    (void)kiss_secp_randomize();
    if (s_session_card)
        kiss_cardwallet_close();       // a seed session replaces a card one
    s_session_card = false;
    s_session = true;
    s_session_gen++;
    s_session_decoy = s_prepared_decoy;
    kiss_session_discard_prepared();
    // A forget of an old way in that a setup owed and never reached (a power
    // cut before its retry) is settled here, as the session opens, before
    // anything in it can write a new word.
    kiss_seed_settle_owed();
    return 0;
}

int kiss_session_open(const char *passphrase)
{
    int rc = kiss_session_prepare(passphrase);
    if (rc == 0)
        rc = kiss_session_activate_prepared();
    return rc;
}

// Locking is also what ends an AMNESIC session: there the mnemonic lives only
// in kiss_seed's RAM copy, so it has to leave with the derived key.
void kiss_session_close(void)
{
    // Everything the session was working on goes with it, not just the key.
    // Nothing dropped the loaded PSBT on lock, so the last transaction --
    // every address and amount in it -- stayed parsed in RAM until something
    // happened to load another. kiss_psbt_load itself returns -1 before
    // reaching its own free() when there is no session, so locking and then
    // opening a file was exactly the sequence that kept it alive.
    //
    // Here rather than in main.c's lock path, so it holds for every way a
    // session ends: the autolock, Settings, and the storage change that closes
    // the session to prove the key left RAM.
    kiss_psbt_free();
    kiss_session_discard_prepared();
    wally_bzero(&s_master, sizeof(s_master));
    account_forget();
    if (s_session_card)
        kiss_cardwallet_close();
    s_session = false;
    s_session_gen++;
    s_session_decoy = false;
    s_session_card = false;
    kiss_seed_forget();
}

int kiss_session_open_card(void)
{
    if (!kiss_cardwallet_active())
        return 1;
    kiss_session_discard_prepared();
    wally_bzero(&s_master, sizeof s_master);
    account_forget();
    s_session = true;
    s_session_gen++;
    s_session_decoy = false;           // a card holds one wallet; no decoy
    s_session_card = true;
    return 0;
}

int kiss_session_card(void)
{
    return s_session && s_session_card;
}

int kiss_session_decoy(void)
{
    return s_session && s_session_decoy;
}

// The unlock used to derive the seed TWICE: once to open the session and once
// more, immediately after, only to learn what the keys are called. Measured on
// the device that second derivation was 471 ms of the 1620 ms the panel sat
// dead between the unlock stroke and the home -- all of it recomputing a number
// that was already sitting in s_master.
//
// Same answer by construction: fingerprint_of derives its own master from the
// same seed and the same passphrase and takes the fingerprint of that. This is
// the fingerprint of the master the session actually opened, which is the more
// honest of the two anyway -- it cannot report a key the session is not using.
int kiss_session_fingerprint(uint8_t out[4])
{
    if (!s_session || !out)
        return 1;
    if (s_session_card)
        return kiss_cardwallet_fingerprint(out) == 0 ? 0 : 2;
    uint8_t fp[BIP32_KEY_FINGERPRINT_LEN];
    if (bip32_key_get_fingerprint(&s_master, fp, sizeof fp) != WALLY_OK)
        return 2;
    memcpy(out, fp, 4);
    return 0;
}

// The prepared key's identity, for a passphrase that is being CHECKED rather
// than used. kiss_session_prepare derives beside the live session and
// kiss_session_discard_prepared drops it, so the whole check leaves the open
// session exactly as it found it -- which is the property that makes it safe
// to offer on a screen an owner reaches with their coins already unlocked.
int kiss_session_prepared_fingerprint(uint8_t out[4])
{
    if (!s_prepared_session || !out)
        return 1;
    uint8_t fp[BIP32_KEY_FINGERPRINT_LEN];
    if (bip32_key_get_fingerprint(&s_prepared_master, fp, sizeof fp) != WALLY_OK)
        return 2;
    memcpy(out, fp, 4);
    return 0;
}

static int master_xpub(const struct ext_key *k, char *out, size_t out_len)
{
    char *b58 = NULL;
    if (bip32_key_to_base58(k, BIP32_FLAG_KEY_PUBLIC, &b58) != WALLY_OK || !b58)
        return 2;
    size_t n = strlen(b58);
    int rc = n < out_len ? 0 : 3;
    if (rc == 0) memcpy(out, b58, n + 1);
    wally_free_string(b58);
    return rc;
}

int kiss_session_xpub(char *out, size_t out_len)
{
    if (!out || !out_len || !s_session || s_session_card)
        return 1;
    return master_xpub(&s_master, out, out_len);
}

int kiss_session_prepared_xpub(char *out, size_t out_len)
{
    if (!out || !out_len || !s_prepared_session)
        return 1;
    return master_xpub(&s_prepared_master, out, out_len);
}

int kiss_session_passphrase_check(const char *passphrase,
                                  uint8_t seed_fp_out[4])
{
    if (seed_fp_out)
        memset(seed_fp_out, 0, 4);
    if (!seed_fp_out || !passphrase || !passphrase[0])
        return 1;
    if (!s_session || s_session_card)
        return 1;
    if (wally_init(0) != WALLY_OK)
        return 1;

    char words[WSEED_MAX_MNEMONIC];
    if (kiss_seed_load(words, sizeof words) != 0)
        return 2;

    // single exit below: everything derived here is wiped on every path
    uint8_t seed[BIP39_SEED_LEN_512];
    size_t seed_len = 0;
    struct ext_key with = {0}, bare = {0};
    uint8_t fp[BIP32_KEY_FINGERPRINT_LEN];
    int rc = 0;

    if (bip39_mnemonic_to_seed(words, passphrase, seed, sizeof seed,
                               &seed_len) != WALLY_OK ||
        seed_len != sizeof seed ||
        bip32_key_from_seed(seed, sizeof seed, BIP32_VER_MAIN_PRIVATE, 0,
                            &with) != WALLY_OK)
        rc = 3;
    seed_len = 0;
    if (rc == 0 &&
        (bip39_mnemonic_to_seed(words, NULL, seed, sizeof seed,
                                &seed_len) != WALLY_OK ||
         seed_len != sizeof seed ||
         bip32_key_from_seed(seed, sizeof seed, BIP32_VER_MAIN_PRIVATE, 0,
                             &bare) != WALLY_OK))
        rc = 3;
    wally_bzero(words, sizeof words);
    wally_bzero(seed, sizeof seed);

    if (rc == 0 &&
        (memcmp(with.pub_key, s_master.pub_key, sizeof s_master.pub_key) != 0 ||
         memcmp(with.chain_code, s_master.chain_code,
                sizeof s_master.chain_code) != 0))
        rc = 4;
    if (rc == 0 &&
        bip32_key_get_fingerprint(&bare, fp, sizeof fp) != WALLY_OK)
        rc = 5;
    if (rc == 0)
        memcpy(seed_fp_out, fp, 4);

    wally_bzero(&with, sizeof with);
    wally_bzero(&bare, sizeof bare);
    return rc;
}

int kiss_session_words_check(const char *mnemonic, const char *passphrase)
{
    if (passphrase && !passphrase[0])
        passphrase = NULL;                 // empty = no passphrase (BIP39)
    if (!mnemonic || !mnemonic[0] || !s_session || s_session_card)
        return 1;
    if (wally_init(0) != WALLY_OK)
        return 1;

    // single exit below: everything derived here is wiped on every path
    uint8_t seed[BIP39_SEED_LEN_512];
    size_t seed_len = 0;
    struct ext_key key = {0};
    int rc = 0;
    if (bip39_mnemonic_to_seed(mnemonic, passphrase, seed, sizeof seed,
                               &seed_len) != WALLY_OK ||
        seed_len != sizeof seed ||
        bip32_key_from_seed(seed, sizeof seed, BIP32_VER_MAIN_PRIVATE, 0,
                            &key) != WALLY_OK)
        rc = 3;
    wally_bzero(seed, sizeof seed);
    if (rc == 0 &&
        (memcmp(key.pub_key, s_master.pub_key, sizeof s_master.pub_key) != 0 ||
         memcmp(key.chain_code, s_master.chain_code,
                sizeof s_master.chain_code) != 0))
        rc = 4;
    wally_bzero(&key, sizeof key);
    return rc;
}

int kiss_session_live(void) { return s_session ? 1 : 0; }

uint32_t kiss_session_generation(void) { return s_session_gen; }

const struct ext_key *kiss_session_master(void)
{
    return s_session && !s_session_card ? &s_master : NULL;
}

// ---- network. The master key is network-free; a test network only changes
// the coin type (84h/1h), the address hrp (tb) and the tpub serialization, so
// it can be flipped any time without re-opening the session.
static uint8_t s_net = KISS_NET_DEFAULT_TESTNET;    // see kiss_crypto.h
// Derived, not stored twice for convenience: every line below this one asks
// the BOOLEAN, because signet and testnet are one network to a device that
// cannot see a chain. s_net exists only so the screens can name which.
static bool s_testnet = KISS_NET_DEFAULT_TESTNET != KISS_NET_MAIN;
void kiss_set_network(int net)
{
    s_net = net == KISS_NET_SIGNET ? KISS_NET_SIGNET
          : net != 0              ? KISS_NET_TESTNET
                                  : KISS_NET_MAIN;
    s_testnet = s_net != KISS_NET_MAIN;
}
int kiss_testnet(void) { return s_testnet; }
int kiss_network(void) { return s_net; }
const char *kiss_net_name_of(int net)
{
    return net == KISS_NET_MAIN   ? "MAINNET"
         : net == KISS_NET_SIGNET ? "SIGNET"
                                  : "TESTNET";
}
const char *kiss_net_name(void) { return kiss_net_name_of(s_net); }

static int s_script;   // WSCRIPT_NATIVE / _NESTED / _LEGACY
void kiss_set_script(int script)
{
    s_script = (script == WSCRIPT_NESTED || script == WSCRIPT_LEGACY) ? script : WSCRIPT_NATIVE;
}
int kiss_script(void) { return s_script; }

// BIP44/49/84 purpose for the active script type.
static uint32_t script_purpose(void)
{
    return s_script == WSCRIPT_LEGACY ? 44 : s_script == WSCRIPT_NESTED ? 49 : 84;
}

// The account key is three HARDENED derivations below the master, and every
// address, descriptor and export begins by deriving it again from scratch. One
// address is five derivations; a screen listing twenty is a hundred, sixty of
// them hardened, all on the LVGL task with nothing else able to run. So it is
// cached.
//
// The cache carries the inputs it was derived from and re-derives when they
// change, rather than trusting every setter to remember to invalidate it.
// Network and script type can both change without the session ending, and a
// cache someone has to remember about is a cache that is eventually wrong.
// Session identity is NOT one of those inputs, because it cannot be compared
// -- so open and close clear this explicitly. That is the dangerous case: a
// key surviving into the next session would quietly show the previous wallet's
// addresses, and between the decoy and the real wallet that is the whole
// deniability property gone.
static struct ext_key s_acct;
static bool s_acct_valid;
static bool s_acct_testnet;
static int  s_acct_script;

static void account_forget(void)
{
    wally_bzero(&s_acct, sizeof s_acct);   // a derived PRIVATE key, wiped like the master
    s_acct_valid = false;
}

static int account_key(struct ext_key *out)    // m/<purpose>h/<coin>h/0h
{
    if (s_session_card) {
        // read off the card at unlock, public only, already the right network
        const struct ext_key *k = kiss_cardwallet_account(script_purpose(), s_testnet);
        if (!k)
            return 1;
        memcpy(out, k, sizeof *out);
        return 0;
    }
    if (s_acct_valid && s_acct_testnet == s_testnet && s_acct_script == s_script) {
        memcpy(out, &s_acct, sizeof *out);
        return 0;
    }
    const uint32_t path[3] = {
        BIP32_INITIAL_HARDENED_CHILD + script_purpose(),
        BIP32_INITIAL_HARDENED_CHILD + (s_testnet ? 1 : 0),
        BIP32_INITIAL_HARDENED_CHILD + 0,
    };
    if (bip32_key_from_parent_path(&s_master, path, 3, BIP32_FLAG_KEY_PRIVATE, out) != WALLY_OK)
        return 1;
    memcpy(&s_acct, out, sizeof s_acct);
    s_acct_valid = true;
    s_acct_testnet = s_testnet;
    s_acct_script = s_script;
    return 0;
}

int kiss_session_address(int change, uint32_t index, char *out, size_t out_len)
{
    if (!s_session)
        return 1;
    struct ext_key acct, child;
    if (account_key(&acct))
        return 2;
    const uint32_t path[2] = {(uint32_t)change, index};
    int rc = bip32_key_from_parent_path(&acct, path, 2, BIP32_FLAG_KEY_PUBLIC, &child) == WALLY_OK ? 0 : 3;
    if (rc == 0) {
        char *addr = NULL;
        int ok;
        if (s_script == WSCRIPT_NATIVE) {
            ok = wally_bip32_key_to_addr_segwit(&child, s_testnet ? "tb" : "bc", 0, &addr) == WALLY_OK;
        } else {
            uint32_t flags = s_script == WSCRIPT_LEGACY ? WALLY_ADDRESS_TYPE_P2PKH
                                                        : WALLY_ADDRESS_TYPE_P2SH_P2WPKH;
            uint32_t ver = s_script == WSCRIPT_LEGACY ? (s_testnet ? 0x6F : 0x00)
                                                      : (s_testnet ? 0xC4 : 0x05);
            ok = wally_bip32_key_to_address(&child, flags, ver, &addr) == WALLY_OK;
        }
        if (ok && addr) {
            if (strlen(addr) + 1 <= out_len)
                strcpy(out, addr);
            else
                rc = 4;
            wally_free_string(addr);
        } else {
            rc = 5;
        }
    }
    wally_bzero(&acct, sizeof(acct));
    wally_bzero(&child, sizeof(child));
    return rc;
}

int kiss_address_validate(const char *addr)
{
    if (!addr || !*addr) return WADDR_INVALID;

    int spnet = sp_address_network(addr);
    if (spnet)
        return (spnet == (s_testnet ? 2 : 1)) ? WADDR_CURRENT_NETWORK
                                               : WADDR_WRONG_NETWORK;

    uint8_t script[WALLY_SEGWIT_ADDRESS_PUBKEY_MAX_LEN];
    size_t written = 0;
    const char *cur_hrp = s_testnet ? "tb" : "bc";
    const char *other_hrp = s_testnet ? "bc" : "tb";
    uint32_t cur_net = s_testnet ? WALLY_NETWORK_BITCOIN_TESTNET
                                 : WALLY_NETWORK_BITCOIN_MAINNET;
    uint32_t other_net = s_testnet ? WALLY_NETWORK_BITCOIN_MAINNET
                                   : WALLY_NETWORK_BITCOIN_TESTNET;

    if (wally_addr_segwit_to_bytes(addr, cur_hrp, 0, script, sizeof script,
                                   &written) == WALLY_OK
        || wally_address_to_scriptpubkey(addr, cur_net, script, sizeof script,
                                         &written) == WALLY_OK)
        return WADDR_CURRENT_NETWORK;
    if (wally_addr_segwit_to_bytes(addr, other_hrp, 0, script, sizeof script,
                                   &written) == WALLY_OK
        || wally_address_to_scriptpubkey(addr, other_net, script, sizeof script,
                                         &written) == WALLY_OK)
        return WADDR_WRONG_NETWORK;
    return WADDR_INVALID;
}

// BIP352 silent-payment receive address (sp1/tsp1) for this wallet + network.
// Static and reusable by design - no index. Derived entirely on-device.
int kiss_session_sp_address(char *out, size_t out_len)
{
    if (!s_session)
        return 1;
    if (s_session_card)
        return 6;           // needs the scan and spend keys' hardened path
    uint8_t scan[33], spend[33];
    if (sp_receive_keys(&s_master, s_testnet, scan, spend) != 0)
        return 2;
    return sp_address_encode(scan, spend, s_testnet, out, out_len) == 0 ? 0 : 3;
}

// Scan-key export: sp([fp/352h/coinh/0h]spscan1...) so a scanner (Sparrow/
// Frigate) can detect payments to this wallet's silent-payment address. Carries
// the scan PRIVATE key (never the spend key), so the holder can see but never
// spend. The origin path is the SP account, mirroring how the wpkh descriptor
// shows [fp/84h/coinh/0h].
int kiss_session_sp_scan_export(char *out, size_t out_len)
{
    if (!s_session || s_session_card)
        return 1;           // the scan PRIVATE key never leaves a card
    uint8_t scan_priv[32], spend_pub[33];
    int rc = sp_scan_export_keys(&s_master, s_testnet, scan_priv, spend_pub) == 0 ? 0 : 2;
    uint8_t fp[BIP32_KEY_FINGERPRINT_LEN];
    if (rc == 0 && bip32_key_get_fingerprint(&s_master, fp, sizeof(fp)) != WALLY_OK)
        rc = 3;
    if (rc == 0) {
        char key[128];
        if (sp_scan_encode(scan_priv, spend_pub, s_testnet, key, sizeof key) != 0) {
            rc = 4;
        } else {
            int n = snprintf(out, out_len, "sp([%02x%02x%02x%02x/352h/%dh/0h]%s)",
                             fp[0], fp[1], fp[2], fp[3], s_testnet ? 1 : 0, key);
            if (n < 0 || (size_t)n >= out_len)
                rc = 5;
        }
        wally_bzero(key, sizeof key);
    }
    wally_bzero(scan_priv, sizeof scan_priv);
    return rc;
}

int kiss_session_descriptor(char *out, size_t out_len)
{
    if (!s_session)
        return 1;
    struct ext_key acct;
    if (account_key(&acct))
        return 2;
    uint8_t fp[BIP32_KEY_FINGERPRINT_LEN];
    int rc = kiss_session_fingerprint(fp) == 0 ? 0 : 3;
    if (rc == 0) {
        char *xpub = NULL;
        if (s_testnet && !s_session_card)
            acct.version = BIP32_VER_TEST_PRIVATE;   // serializes as tpub below
        if (bip32_key_to_base58(&acct, BIP32_FLAG_KEY_PUBLIC, &xpub) == WALLY_OK) {
            // descriptor wrapper matches the script type; xpub/tpub carries the
            // account key (Sparrow derives the address style from the wrapper)
            const char *pre = s_script == WSCRIPT_LEGACY ? "pkh("
                            : s_script == WSCRIPT_NESTED ? "sh(wpkh(" : "wpkh(";
            const char *post = s_script == WSCRIPT_NESTED ? "))" : ")";
            int n = snprintf(out, out_len, "%s[%02x%02x%02x%02x/%uh/%dh/0h]%s/<0;1>/*%s",
                             pre, fp[0], fp[1], fp[2], fp[3],
                             (unsigned)script_purpose(), s_testnet ? 1 : 0, xpub, post);
            if (n < 0 || (size_t)n >= out_len)
                rc = 4;
            wally_free_string(xpub);
        } else {
            rc = 5;
        }
    }
    wally_bzero(&acct, sizeof(acct));
    return rc;
}

// SLIP-132 version bytes: how BlueWallet (and Electrum-family wallets) tell
// the address type from the extended-key prefix instead of a descriptor.
static uint32_t slip132_version(void)
{
    if (s_script == WSCRIPT_NATIVE) return s_testnet ? 0x045F1CF6 : 0x04B24746; // vpub/zpub
    if (s_script == WSCRIPT_NESTED) return s_testnet ? 0x044A5262 : 0x049D7CB2; // upub/ypub
    return s_testnet ? 0x043587CF : 0x0488B21E;                                 // tpub/xpub
}

int kiss_session_bw_export(char *out, size_t out_len)
{
    if (!s_session)
        return 1;
    struct ext_key acct;
    if (account_key(&acct))
        return 2;
    uint8_t fp[BIP32_KEY_FINGERPRINT_LEN];
    int rc = kiss_session_fingerprint(fp) == 0 ? 0 : 3;
    if (rc == 0) {
        uint8_t ser[BIP32_SERIALIZED_LEN];
        if (bip32_key_serialize(&acct, BIP32_FLAG_KEY_PUBLIC, ser, sizeof ser) == WALLY_OK) {
            uint32_t v = slip132_version();
            ser[0] = (uint8_t)(v >> 24); ser[1] = (uint8_t)(v >> 16);
            ser[2] = (uint8_t)(v >> 8);  ser[3] = (uint8_t)v;
            char *b58 = NULL;
            if (wally_base58_from_bytes(ser, sizeof ser, BASE58_FLAG_CHECKSUM, &b58) == WALLY_OK) {
                int n = snprintf(out, out_len, "[%02x%02x%02x%02x/%u'/%d'/0']%s",
                                 fp[0], fp[1], fp[2], fp[3],
                                 (unsigned)script_purpose(), s_testnet ? 1 : 0, b58);
                if (n < 0 || (size_t)n >= out_len)
                    rc = 4;
                wally_free_string(b58);
            } else {
                rc = 5;
            }
            wally_bzero(ser, sizeof ser);
        } else {
            rc = 6;
        }
    }
    wally_bzero(&acct, sizeof(acct));
    return rc;
}

// The boot selftest proves the CRYPTO STACK against the published vector —
// deliberately independent of whatever seed the user stored.
#ifdef KISS_RELEASE
// Release: the dev-mnemonic selftest is compiled out entirely (the string must
// not exist in the binary). wally still needs its one-time init at boot.
int kiss_selftest(uint8_t out_fingerprint[4])
{
    if (out_fingerprint)
        memset(out_fingerprint, 0, 4);
    return wally_init(0) == WALLY_OK ? -1 : 1;   // -1 = "not available"
}
#else
int kiss_selftest(uint8_t out_fingerprint[4])
{
    uint8_t fp[4] = {0};
    if (wally_init(0) != WALLY_OK)
        return 1;
    if (bip39_mnemonic_validate(NULL, DEV_MNEMONIC) != WALLY_OK)
        return 2;
    uint8_t seed[BIP39_SEED_LEN_512];
    size_t seed_len = 0;
    if (bip39_mnemonic_to_seed(DEV_MNEMONIC, NULL, seed, sizeof(seed), &seed_len) != WALLY_OK ||
        seed_len != sizeof(seed))
        return 3;
    struct ext_key master;
    int rc = bip32_key_from_seed(seed, sizeof(seed), BIP32_VER_MAIN_PRIVATE, 0, &master) == WALLY_OK ? 0 : 4;
    if (rc == 0 && bip32_key_get_fingerprint(&master, fp, sizeof fp) != WALLY_OK)
        rc = 5;
    wally_bzero(seed, sizeof seed);
    wally_bzero(&master, sizeof master);
    if (out_fingerprint)
        memcpy(out_fingerprint, fp, 4);
    if (rc != 0)
        return rc;
    return memcmp(fp, EXPECTED_FP, 4) == 0 ? 0 : 6;
}
#endif  // KISS_RELEASE

// Unlike kiss_selftest above, this one is NOT compiled out in release. It
// carries no mnemonic: BSV_KEY is a published test value derived from an ASCII
// label, so nothing seed-shaped enters the binary. Release is also the only
// build that matters here — a field unit is the thing whose secp256k1 nobody
// has ever watched sign. Cost is two signatures, once, at boot.
// -1 = not run yet. Cached because kiss_psbt_sign consults it on every sign
// and the answer cannot change within a boot.
static int s_sign_selftest = -1;

#ifndef KISS_RELEASE
static int s_sign_force_fail;
void kiss_sign_selftest_force_fail(int on)
{
    s_sign_force_fail = on ? 1 : 0;
    s_sign_selftest = -1;   // the forced answer differs, so drop the cache
}
#endif

int kiss_sign_selftest(void)
{
    uint8_t sig[64];
    if (s_sign_selftest >= 0)
        return s_sign_selftest;
#ifndef KISS_RELEASE
    if (s_sign_force_fail)
        return s_sign_selftest = 99;
#endif
    if (wally_init(0) != WALLY_OK)
        return s_sign_selftest = 1;
    // ECDSA: RFC6979 + low-R grinding. BSV_MSG needs five grind rounds to
    // reach this R, so plain RFC6979 cannot produce these bytes.
    if (wally_ec_sig_from_bytes(BSV_KEY, sizeof BSV_KEY, BSV_MSG, sizeof BSV_MSG,
                                EC_FLAG_ECDSA | EC_FLAG_GRIND_R,
                                sig, sizeof sig) != WALLY_OK)
        return s_sign_selftest = 2;
    if (memcmp(sig, BSV_ECDSA, sizeof sig) != 0)
        return s_sign_selftest = 3;
    // Schnorr: BIP340 with no aux, the shape sp_schnorr_sign uses. A NULL aux
    // is BIP340's aux_rand = 0, so these bytes are what the reference signer
    // produces and what a second signer that has never heard of KISS produces.
    if (wally_ec_sig_from_bytes_aux(BSV_KEY, sizeof BSV_KEY, BSV_MSG, sizeof BSV_MSG,
                                    NULL, 0,
                                    EC_FLAG_SCHNORR, sig, sizeof sig) != WALLY_OK)
        return s_sign_selftest = 4;
    if (memcmp(sig, BSV_SCHNORR, sizeof sig) != 0)
        return s_sign_selftest = 5;
    return s_sign_selftest = 0;
}
