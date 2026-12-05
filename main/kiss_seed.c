// Step 7: the user's own seed — BIP39 helpers (libwally) + persistence.
// Device: NVS blob (plaintext until step 8 enables flash encryption).
// Desktop tests: a plain file, so /tmp/kisstest exercises identical logic.
#include "kiss_seed.h"
#include "kiss_seed_sd.h"
#include "platform_sd.h"
#include "kiss_usage.h"
#include "kiss_payee.h"
#include "kiss_backup.h"   // the paper check dies with the wallet it was about
#include "kiss_duress.h"   // and so does the stroke that opened it
#include "kiss_cards_q.h" // the blind draw's judge, reused on imports
#include "kiss_cardwallet.h" // the remembered card goes with a full erase

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <wally_bip39.h>
#include <wally_core.h>
#include <wally_bip32.h>
#include <wally_crypto.h>
#include "kiss_lookalike.h"

#ifdef ESP_PLATFORM
#include "esp_efuse.h"
#include "esp_flash_encrypt.h"   // which MODE the flash fuses say
#include "esp_secure_boot.h"     // whether the bootloader is judged at all
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"
#else
#include <errno.h>
#include <unistd.h>
#include "kiss_simpath.h"
// Under KISS_SIM_TMP (kiss_simpath.h), which is /tmp unless a run sets it. The
// accessors keep every call site the shape it already had, including the ones
// that name two of these in one expression.
KISS_SIM_PATH_FN(seed_file_path, "kiss_seed.txt")
KISS_SIM_PATH_FN(mode_file_path, "kiss_seed_mode.txt")
KISS_SIM_PATH_FN(seed_tmp_path,  "kiss_seed.txt.tmp")
KISS_SIM_PATH_FN(mode_tmp_path,  "kiss_seed_mode.txt.tmp")
KISS_SIM_PATH_FN(entq_file_path, "kiss_seed_entq.txt")
KISS_SIM_PATH_FN(ents_file_path, "kiss_seed_ents.txt")
KISS_SIM_PATH_FN(owed_file_path, "kiss_seed_owed.txt")
#define SEED_FILE seed_file_path()
#define MODE_FILE mode_file_path()
#define SEED_TMP  seed_tmp_path()
#define MODE_TMP  mode_tmp_path()
#define ENTQ_FILE entq_file_path()
#define ENTS_FILE ents_file_path()
#define OWED_FILE owed_file_path()
static unsigned s_seed_test_fail;
static unsigned s_seed_test_fail_again;
static int s_seed_test_skip;
void kiss_seed_test_fail_next(unsigned flags)
{
    s_seed_test_fail = flags;
    s_seed_test_fail_again = 0;
    s_seed_test_skip = 0;
}
void kiss_seed_test_fail_skip(int n) { s_seed_test_skip = n; }
void kiss_seed_test_fail_twice(unsigned flags)
{
    s_seed_test_fail = flags;
    s_seed_test_fail_again = flags;
}
static int seed_test_fail(unsigned flag)
{
    if (!(s_seed_test_fail & flag)) return 0;
    if (s_seed_test_skip > 0) { s_seed_test_skip--; return 0; }
    if (s_seed_test_fail_again & flag)
        s_seed_test_fail_again &= ~flag;
    else
        s_seed_test_fail &= ~flag;
    return 1;
}
#endif

// ---- storage backends ----
//
// KEEP holds a sealed blob (kiss_seed_sd.h, NVS domain). The tag is the
// point: flash encryption is XTS and carries none, so without it an altered or
// half-written seed decrypts to garbage that the device cannot tell apart from
// a hardware fault. The ciphertext around it buys no secrecy here -- the key
// lives in the same partition -- and no screen may claim it does.
//
// Three outcomes, not two. A seed that fails its tag is NOT an empty slot: a
// device that confuses the two offers to make a new wallet over a seed it just
// refused to load, which is the worst possible reading of a bad byte.
#define KEEP_OK      0
#define KEEP_ABSENT  (-1)
#define KEEP_BAD     (-2)

// Set when the last read found the pre-tag plaintext format, so the caller can
// migrate it. Read paths must stay side effect free: they run inside
// verify-after-write, and a partition erase in there would be a disaster.
static int s_keep_legacy;

static int keep_unseal(const uint8_t *blob, size_t blob_len,
                       char *out, size_t out_len)
{
    uint8_t key[32];
    if (sd_seed_domain_key(SDSEED_DOM_NVS, key) != 0)
        return KEEP_BAD;                // the key is gone; the words are not readable
    int rc = sd_seed_open_in(SDSEED_DOM_NVS, key, blob, blob_len, out, out_len)
           == 0 ? KEEP_OK : KEEP_BAD;
    wally_bzero(key, sizeof key);
    return rc;
}

static int storage_read_keep(char *out, size_t out_len)
{
    s_keep_legacy = 0;
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    esp_err_t orc = nvs_open("kiss", NVS_READONLY, &h);
    if (orc != ESP_OK)
        // A missing namespace is an empty slot; anything else (a corrupt
        // area) is damage and must never read as absent, or setup would
        // offer a fresh wallet over it.
        return orc == ESP_ERR_NVS_NOT_FOUND ? KEEP_ABSENT : KEEP_BAD;
    uint8_t blob[SDSEED_MAX_BLOB];
    size_t blen = sizeof blob;
    esp_err_t err = nvs_get_blob(h, "wblob", blob, &blen);
    if (err == ESP_OK) {
        nvs_close(h);
        int rc = keep_unseal(blob, blen, out, out_len);
        wally_bzero(blob, sizeof blob);
        return rc;
    }
    wally_bzero(blob, sizeof blob);
    if (err != ESP_ERR_NVS_NOT_FOUND) {
        nvs_close(h);
        return KEEP_BAD;                // a real read failure, not an empty slot
    }
    // Pre-tag devices. The words are still theirs; kiss_seed_load migrates.
    size_t len = out_len;
    esp_err_t nrc = nvs_get_str(h, "words", out, &len);
    // nvs_get_str answers ESP_ERR_NVS_INVALID_LENGTH to an entry longer than
    // out_len. That is damage, not absence: a bad string must never read as
    // an empty slot, or setup would offer a fresh wallet over it.
    int rc = nrc == ESP_OK ? KEEP_OK
           : nrc == ESP_ERR_NVS_NOT_FOUND ? KEEP_ABSENT : KEEP_BAD;
    nvs_close(h);
    if (rc == KEEP_OK && kiss_seed_validate(out) != 0) {
        wally_bzero(out, out_len);
        return KEEP_BAD;
    }
    if (rc == KEEP_OK) s_keep_legacy = 1;
    return rc;
#else
    FILE *f = fopen(SEED_FILE, "rb");
    if (!f)
        return KEEP_ABSENT;
    uint8_t blob[SDSEED_MAX_BLOB];
    size_t n = fread(blob, 1, sizeof blob, f);
    fclose(f);
    if (n == 0)
        return KEEP_ABSENT;
    // The magic discriminates the two formats on host, where both live in one
    // file. A sealed blob always starts with it; a mnemonic never can.
    if (n > SDSEED_MAGIC_LEN &&
        memcmp(blob, SDSEED_MAGIC, SDSEED_MAGIC_LEN) == 0) {
        int rc = keep_unseal(blob, n, out, out_len);
        wally_bzero(blob, sizeof blob);
        return rc;
    }
    if (n >= out_len) {
        wally_bzero(blob, sizeof blob);
        return KEEP_BAD;
    }
    memcpy(out, blob, n);
    out[n] = 0;
    wally_bzero(blob, sizeof blob);
    // The magic chose this branch, so damage that lands in the first eight
    // bytes arrives here looking like the pre-tag format. Only something that
    // is actually a mnemonic may be treated as one; anything else is damage,
    // and saying so is the difference between a refusal and garbage words.
    if (kiss_seed_validate(out) != 0) {
        wally_bzero(out, out_len);
        return KEEP_BAD;
    }
    s_keep_legacy = 1;
    return KEEP_OK;
#endif
}

static int storage_mode_read_checked(int *out_mode);
static int storage_mode_read(void);
static int storage_mode_write(int mode);
static int storage_read_sd(char *out, size_t out_len);

// From SD, a KEEP candidate that did not publish comes off flash only while
// the card wallet still stands: the mode reads SD and the card file opens.
// The mode alone proves nothing about the card, and without the card the
// candidate may be the only copy of the words.
static bool sd_wallet_stands(void)
{
    int m = -1;
    if (storage_mode_read_checked(&m) != 0 || m != WSEED_MODE_SD)
        return false;
    char cur[WSEED_MAX_MNEMONIC];
    const bool ok = storage_read_sd(cur, sizeof cur) == WSEED_OK;
    wally_bzero(cur, sizeof cur);
    return ok;
}

static int keep_seal(const char *words, uint8_t *blob, size_t *blen)
{
    uint8_t key[32];
    if (sd_seed_domain_key(SDSEED_DOM_NVS, key) != 0)
        return -1;
    int rc = sd_seed_seal_in(SDSEED_DOM_NVS, key, words, blob, SDSEED_MAX_BLOB,
                             blen);
    wally_bzero(key, sizeof key);
    return rc;
}

// KEEP mode's words and mode flag are one NVS commit on-device. A power loss
// must never leave a newly persisted seed paired with AMNESIC UI state.
#ifdef ESP_PLATFORM
// Setter errors returned from the argument checks, before anything is
// written. Every other error, NOT_ENOUGH_SPACE and REMOVE_FAILED included,
// may follow a partial or a whole write.
static bool nvs_refused(esp_err_t e)
{
    return e == ESP_ERR_NVS_INVALID_HANDLE || e == ESP_ERR_NVS_READ_ONLY ||
           e == ESP_ERR_NVS_KEY_TOO_LONG || e == ESP_ERR_NVS_VALUE_TOO_LONG;
}
#endif

static int storage_write_keep(const char *words)
{
    int old_mode = storage_mode_read();
    uint8_t blob[SDSEED_MAX_BLOB];
    size_t blen = 0;
    if (keep_seal(words, blob, &blen) != 0) {
        wally_bzero(blob, sizeof blob);
        return WSEED_ERR_SD_IO;
    }
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK) {
        wally_bzero(blob, sizeof blob);
        return WSEED_ERR_SD_IO;
    }
    int rc;
    // NVS writes each key as it is set, and even a failed set can come after
    // the new value landed (ESP_ERR_NVS_REMOVE_FAILED writes it, then fails
    // to remove the old one). So once "wblob" has been tried, a failure is
    // judged by reading back below, never reported as "nothing was saved".
    bool maybe_landed = false;
    bool refused = false;               // the blob setter wrote nothing
    if (old_mode == WSEED_MODE_SD) {
        // NVS commit is not a multi-key transaction. Persist and verify the
        // destination words while SD remains authoritative, then flip mode.
        const esp_err_t be = nvs_set_blob(h, "wblob", blob, blen);
        refused = nvs_refused(be);
        rc = be == ESP_OK &&
             nvs_commit(h) == ESP_OK ? WSEED_OK : WSEED_ERR_SD_IO;
        if (rc == WSEED_OK) {
            char verify[WSEED_MAX_MNEMONIC];
            rc = storage_read_keep(verify, sizeof verify) == KEEP_OK &&
                 strcmp(verify, words) == 0 ? WSEED_OK : WSEED_ERR_VERIFY;
            wally_bzero(verify, sizeof verify);
        }
        if (rc == WSEED_OK &&
            (nvs_set_u8(h, "smode", WSEED_MODE_KEEP) != ESP_OK ||
             nvs_commit(h) != ESP_OK))
            rc = WSEED_ERR_SD_IO;
        if (rc != WSEED_OK) {
            // The blob may be in flash whichever step failed. It is only a
            // candidate while the card wallet stands, and comes off then;
            // otherwise it may be the wallet, or the only copy, and stays.
            if (sd_wallet_stands()) {
                esp_err_t er = nvs_erase_key(h, "wblob");
                rc = (er == ESP_OK || er == ESP_ERR_NVS_NOT_FOUND) &&
                     nvs_commit(h) == ESP_OK
                   ? WSEED_ERR_SD_IO : WSEED_ERR_ROLLBACK;
            } else {
                rc = WSEED_ERR_SD_IO;
                maybe_landed = true;
            }
        }
    } else {
        const esp_err_t be = nvs_set_blob(h, "wblob", blob, blen);
        refused = nvs_refused(be);
        rc = be == ESP_OK &&
             nvs_set_u8(h, "smode", WSEED_MODE_KEEP) == ESP_OK &&
             nvs_commit(h) == ESP_OK ? WSEED_OK : WSEED_ERR_SD_IO;
        maybe_landed = rc != WSEED_OK;
    }
    nvs_close(h);
#else
    // Build the host destination in a temp first. It is promoted in the order
    // appropriate to its source, with rollback on every injected failure.
    bool maybe_landed = false;
    bool refused = false;
    int rc = WSEED_OK;
    if (seed_test_fail(WSEED_TEST_FAIL_KEEP_REJECT)) {
        rc = WSEED_ERR_SD_IO;           // refused before writing anything
        maybe_landed = true;
        refused = true;
        goto judged;
    }
    FILE *f = fopen(SEED_TMP, "wb");
    if (!f) {
        wally_bzero(blob, sizeof blob);
        return WSEED_ERR_SD_IO;
    }
    rc = fwrite(blob, 1, blen, f) == blen ? WSEED_OK : WSEED_ERR_SD_IO;
    if (rc == WSEED_OK && fflush(f) != 0) rc = WSEED_ERR_SD_IO;
    if (rc == WSEED_OK && fsync(fileno(f)) != 0) rc = WSEED_ERR_SD_IO;
    if (fclose(f) != 0) rc = WSEED_ERR_SD_IO;
    if (rc != WSEED_OK) {
        (void)remove(SEED_TMP);
        wally_bzero(blob, sizeof blob);
        return rc;
    }

    if (old_mode == WSEED_MODE_SD) {
        // Destination first. Card remains authoritative until KEEP publishes.
        if (rename(SEED_TMP, SEED_FILE) != 0)
            return WSEED_ERR_SD_IO;
        if (storage_mode_write(WSEED_MODE_KEEP) != 0) {
            if (!sd_wallet_stands()) {
                // As on device: without the card wallet the new file may be
                // the only copy, so it stays and the readback below judges it.
                rc = WSEED_ERR_SD_IO;
                maybe_landed = true;
            } else {
                if (seed_test_fail(WSEED_TEST_FAIL_SEED_REMOVE) ||
                    (remove(SEED_FILE) != 0 && errno != ENOENT)) {
                    // The rollback could not remove the verified KEEP copy.
                    // Retry the publish now that one-shot faults are consumed.
                    // CLEANUP always means the destination is active.
                    if (storage_mode_write(WSEED_MODE_KEEP) == 0)
                        return WSEED_ERR_CLEANUP;
                    if (remove(SEED_FILE) != 0 && errno != ENOENT)
                        return WSEED_ERR_ROLLBACK;
                }
                return WSEED_ERR_SD_IO;         // rolled back; SD still active
            }
        }
    } else {
        // AMNESIC/setup: mode first, then promote. If promotion fails, restore
        // the previous promise before returning.
        if (storage_mode_write(WSEED_MODE_KEEP) != 0) {
            (void)remove(SEED_TMP);
            return WSEED_ERR_SD_IO;
        }
        if (rename(SEED_TMP, SEED_FILE) != 0) {
            if (storage_mode_write(old_mode) != 0) return WSEED_ERR_ROLLBACK;
            (void)remove(SEED_TMP);
            return WSEED_ERR_SD_IO;
        }
    }
    // The device's late failure: both writes went through and a step after
    // them reported an error anyway.
    if (seed_test_fail(WSEED_TEST_FAIL_KEEP_LATE)) {
        rc = WSEED_ERR_SD_IO;
        maybe_landed = true;
    }
judged:
#endif
    wally_bzero(blob, sizeof blob);
    if (rc != WSEED_OK && !maybe_landed)
        return rc;

    // Verify through the full public read path, tag included, the way SD
    // already does. After a late failure this read is the verdict: the new
    // words under KEEP is a save, anything else may be half of one (VERIFY,
    // which the caller keeps the staging for). A blob that cannot be opened
    // must never be published as a wallet, whatever the write layer reported.
    char verify[WSEED_MAX_MNEMONIC];
    int mode = -1;
    const int kr = storage_read_keep(verify, sizeof verify);
    const bool mine = kr == KEEP_OK && strcmp(verify, words) == 0;
    rc = mine && storage_mode_read_checked(&mode) == 0 &&
         mode == WSEED_MODE_KEEP ? WSEED_OK : WSEED_ERR_VERIFY;
    // A setter that refused before writing, with the old words still
    // opening: the new words never landed. A plain failure, so the current
    // wallet keeps its way in. Any other failure may still land the new
    // words on the next start, so it keeps the staging.
    if (rc != WSEED_OK && maybe_landed && refused && kr == KEEP_OK && !mine)
        rc = WSEED_ERR_SD_IO;
#ifndef ESP_PLATFORM
    // After the write, deliberately: the point of this failure is that the new
    // blob is already committed over the old one when it fires.
    if (seed_test_fail(WSEED_TEST_FAIL_VERIFY))
        rc = WSEED_ERR_VERIFY;
#endif
    wally_bzero(verify, sizeof verify);
    return rc;
}

#ifdef ESP_PLATFORM
// Non-secret settings that must survive an erase. Named here because erasing
// is a WHOLE-PARTITION operation: everything else in NVS goes with it, and
// dumping someone back into English is a rotten way to end a wipe.
// "denom" was stored beside these from the day the unit preference landed and
// was never preserved, so every erase silently reset sats/BTC; "prst" rides
// with it because an owner who turned history off expects the next wallet to
// inherit that answer.
// "gwayin" is the way in's version marker (kiss_duress_migrate). It has to
// outlive the wipe: without it the next boot migrates again and erases the
// word written after the wipe, during the new setup.
static const char *const KEEP_KEYS[] = { "testnet", "script", "accent", "lang",
                                         "denom", "prst", "flip", "gwayin" };
#define N_KEEP (sizeof KEEP_KEYS / sizeof KEEP_KEYS[0])
#endif

// nvs_erase_key is a LOGICAL delete. NVS is log-structured, so the old entry
// stays on its page, readable to anyone who dumps the chip, until a compaction
// that may never come. On the encrypted-release lane that residue is
// ciphertext and harmless; on a plaintext board it is the seed.
//
// This one function sits behind BOTH "ERASE THIS WALLET" and amnesic mode, and
// amnesic mode's whole promise is that a device which gets searched holds no
// wallet bytes at all. A logical delete does not deliver that, so erase the
// flash sectors themselves and put the preferences back afterwards.
//
// 0 on success. -1 only when nothing was erased; ERASE_BEGUN when a failure
// came after the erase started, so the stored wallet may already be gone and
// the caller's copy in RAM may be the last one.
#define ERASE_BEGUN (-2)
static int storage_erase(int mode_after)
{
    if (mode_after != WSEED_MODE_KEEP && mode_after != WSEED_MODE_AMNESIC)
        return -1;
#ifndef ESP_PLATFORM
    // The device's early failure (NVS will not deinit): nothing erased.
    if (seed_test_fail(WSEED_TEST_FAIL_ERASE_EARLY))
        return -1;
#endif
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    uint8_t keep[N_KEEP];
    bool have[N_KEEP];
    uint16_t terms = 0;
    bool have_terms = false;

    for (size_t i = 0; i < N_KEEP; i++)
        have[i] = false;
    if (nvs_open("kiss", NVS_READONLY, &h) == ESP_OK) {
        for (size_t i = 0; i < N_KEEP; i++)
            have[i] = nvs_get_u8(h, KEEP_KEYS[i], &keep[i]) == ESP_OK;
        // The terms this owner has read, carried across the wipe. Not a
        // preference and not a secret: it is what they have LEARNED, and
        // making somebody read all ten again because they erased a seed is a
        // worse outcome than the leak of "this device has been used", which
        // the home page implies anyway. u16, so it cannot ride KEEP_KEYS.
        have_terms = nvs_get_u16(h, "trms", &terms) == ESP_OK;
        nvs_close(h);
    }

    // deinit explicitly: every handle above is closed, and erasing a partition
    // that is still initialized is not portable across IDF versions
    esp_err_t err = nvs_flash_deinit();
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_INITIALIZED)
        return -1;
    // From here on the erase may have begun: an erase that reports an error
    // may still have gone part way, as the scrub below says.
    if (nvs_flash_erase() != ESP_OK) {
        (void)nvs_flash_init();             // leave NVS usable if erase failed
        return ERASE_BEGUN;
    }
    if (nvs_flash_init() != ESP_OK)
        return ERASE_BEGUN;

    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK)
        return ERASE_BEGUN;                // erased: the wallet is gone
    int rc = 0;
    for (size_t i = 0; i < N_KEEP; i++)
        if (have[i] && nvs_set_u8(h, KEEP_KEYS[i], keep[i]) != ESP_OK)
            rc = -1;
    if (have_terms && nvs_set_u16(h, "trms", terms) != ESP_OK)
        rc = -1;
    if (rc == 0 &&
        nvs_set_u8(h, "smode", (uint8_t)mode_after) != ESP_OK)
        rc = -1;
    if (rc == 0 && nvs_commit(h) != ESP_OK)
        rc = -1;
    nvs_close(h);
#else
    int rc = 0;
    if (remove(SEED_FILE) != 0 && errno != ENOENT)
        rc = -1;
    if (remove(SEED_TMP) != 0 && errno != ENOENT)
        rc = -1;
    // The two facts ABOUT the seed go with the seed. On device this is free --
    // nvs_flash_erase takes the whole partition and only KEEP_KEYS come back --
    // and the host was quietly keeping them, so a wiped simulator answered HOW
    // YOUR KEYS WERE MADE with the method of a wallet that no longer existed.
    // Neither is in KEEP_KEYS on purpose: they describe a seed, not a setting.
    if (remove(ENTQ_FILE) != 0 && errno != ENOENT)
        rc = -1;
    if (remove(ENTS_FILE) != 0 && errno != ENOENT)
        rc = -1;
    // An owed forget, which the partition erase also takes on device.
    if (remove(OWED_FILE) != 0 && errno != ENOENT)
        rc = -1;
    // The remembered Satochip card, which the partition erase also takes on
    // device: a wiped signer takes the next card as new.
    if (kiss_cardwallet_forget_card() != 0)
        rc = -1;
    if (rc == 0)
        rc = storage_mode_write(mode_after);
#endif
    if (rc != 0)
        return ERASE_BEGUN;
    // The partition erase above already took the flash key on device. Say so
    // explicitly so the host build ends in the same state and the tests can
    // see the seed become unreadable rather than merely absent.
    if (sd_seed_forget_flash_key() != 0)
        return ERASE_BEGUN;
    int verify = -1;
    return storage_mode_read_checked(&verify) == 0 && verify == mode_after
         ? 0 : ERASE_BEGUN;
}

// Residue scrub, after one KEEP wallet has replaced another.
//
// storage_write_keep persists the new mnemonic with nvs_set_str, which is a
// LOGICAL overwrite for exactly the reason spelled out above nvs_erase_key: NVS
// is log structured, so the mnemonic that was just replaced stays on its page,
// readable to anyone who dumps the chip. ERASE THIS WALLET takes the sector
// path because of that. START A NEW WALLET did not, so the wallet an owner
// deliberately walked away from outlived the act of walking away, on the one
// storage mode that is the default.
//
// Deliberately runs AFTER the replacement has committed and verified, not
// before. fp_tap_cb's whole invariant is "a failed commit leaves the old wallet
// untouched"; erasing first would trade a residue bug for a device that can end
// up holding nothing.
//
// Returns 0 on success, or if the erase never ran -- the new wallet is live and
// correct either way, and residue is a hardening miss, not a commit failure.
// -1 ONLY when the partition was erased and the words could not be put back,
// which is the one case where the caller must not report success.
static int storage_scrub_keep(const char *words)
{
#ifndef ESP_PLATFORM
    // Erased, and the words did not go back: the exact shape of the -1 below,
    // reproduced rather than described, so the caller's handling of it is what
    // the test actually exercises.
    if (seed_test_fail(WSEED_TEST_FAIL_SCRUB)) {
        (void)remove(SEED_FILE);
        return -1;
    }
#endif
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    uint8_t keep[N_KEEP];
    bool have[N_KEEP];
    // The remembered smartcard (kiss_cardwallet) is the owner's card, not
    // the wallet being replaced: it stays until FORGET OLD CARD or the full
    // erase. A public key, so nothing secret is carried across.
    static const char *const CARD_KEYS[2] = { "cardak", "skcardak" };
    uint8_t card[2][65];
    bool have_card[2] = { false, false };

    for (size_t i = 0; i < N_KEEP; i++)
        have[i] = false;
    // A card key that cannot be read cleanly (no handle, a read error, a
    // wrong length) is not "no card": erasing then would drop the owner's
    // card and let the next one in as first use. Skip the scrub instead;
    // the residue stays, the new wallet stands, as on any failed erase.
    if (nvs_open("kiss", NVS_READONLY, &h) != ESP_OK)
        return 0;
    // The same for a setting: only "not found" means absent. A setting that
    // could not be read would be left out of the restore and lost.
    bool card_unclear = false;
    for (size_t i = 0; i < N_KEEP; i++) {
        esp_err_t ke = nvs_get_u8(h, KEEP_KEYS[i], &keep[i]);
        have[i] = ke == ESP_OK;
        if (!have[i] && ke != ESP_ERR_NVS_NOT_FOUND)
            card_unclear = true;
    }
    for (int i = 0; i < 2; i++) {
        size_t len = 65;
        esp_err_t ce = nvs_get_blob(h, CARD_KEYS[i], card[i], &len);
        have_card[i] = ce == ESP_OK && len == 65;
        if (!have_card[i] && ce != ESP_ERR_NVS_NOT_FOUND)
            card_unclear = true;
    }
    nvs_close(h);
    if (card_unclear)
        return 0;

    esp_err_t err = nvs_flash_deinit();
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_INITIALIZED)
        return 0;                       // nothing erased; the new wallet stands
    // An erase that reports an error may still have gone part way, so it is
    // not taken as "nothing erased": everything is put back and read back
    // below, as after a clean erase.
    (void)nvs_flash_erase();
    if (nvs_flash_init() != ESP_OK)
        return -1;                      // erased, and NVS will not come back

    // Past this point the words exist only in the caller's buffer. Retry once:
    // a fresh partition has every reason to accept a write, and the cost of
    // giving up here is a device with no wallet on it.
    //
    // Seal before the handle is opened, not inside the loop. The erase took
    // the device key with it, so this mints a fresh one through its own NVS
    // handle, and doing that under a handle we already hold is the kind of
    // nesting that differs between IDF versions.
    // Each part is written until it has been committed once, and a later
    // attempt touches only what is still missing: the wallet written by the
    // first attempt is not undone by a failure in the second.
    bool wallet_ok = false, prefs_ok = false, card_ok = false;
    uint8_t blob[SDSEED_MAX_BLOB];
    size_t blen = 0;
    for (int attempt = 0; attempt < 2 && !(wallet_ok && prefs_ok && card_ok);
         attempt++) {
        if (!wallet_ok && keep_seal(words, blob, &blen) != 0)
            continue;
        if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK)
            continue;
        bool w = wallet_ok, p = prefs_ok, c = card_ok;
        if (!p) {
            p = true;
            for (size_t i = 0; i < N_KEEP; i++)
                if (have[i] && nvs_set_u8(h, KEEP_KEYS[i], keep[i]) != ESP_OK)
                    p = false;
        }
        // A card that does not come back would let the next card in as
        // first use, so it is tried again like the rest. It stays out of the
        // result: the words are back, and -1 would tell the caller they are
        // not.
        if (!c) {
            c = true;
            for (int i = 0; i < 2; i++)
                if (have_card[i] &&
                    nvs_set_blob(h, CARD_KEYS[i], card[i], 65) != ESP_OK)
                    c = false;
        }
        if (!w)
            w = nvs_set_blob(h, "wblob", blob, blen) == ESP_OK &&
                nvs_set_u8(h, "smode", WSEED_MODE_KEEP) == ESP_OK;
        if (nvs_commit(h) == ESP_OK) {
            wallet_ok = w;
            prefs_ok = p;
            card_ok = c;
        }
        nvs_close(h);
    }
    wally_bzero(blob, sizeof blob);
    // The result is the wallet read back below, not these flags: a wallet
    // that is there and right is not a lost one because a setting or the
    // card key failed to come back, and those are logged instead.
    if (!card_ok)
        ESP_LOGE("seed", "remembered card lost in the scrub");
    if (!prefs_ok)
        ESP_LOGE("seed", "a setting was lost in the scrub");
#else
    // Host has no log-structured store to leave residue in: storage_write_keep
    // renames over the file. Do the same work anyway so the desktop tests walk
    // this path and assert the contract (right words, mode still KEEP) that the
    // device branch has to keep.
    if (remove(SEED_FILE) != 0 && errno != ENOENT)
        return 0;
    uint8_t blob[SDSEED_MAX_BLOB];
    size_t blen = 0;
    if (keep_seal(words, blob, &blen) != 0) {
        wally_bzero(blob, sizeof blob);
        return -1;
    }
    FILE *f = fopen(SEED_FILE, "wb");
    if (!f) {
        wally_bzero(blob, sizeof blob);
        return -1;
    }
    int rc = fwrite(blob, 1, blen, f) == blen ? 0 : -1;
    if (rc == 0 && fflush(f) != 0) rc = -1;
    if (rc == 0 && fsync(fileno(f)) != 0) rc = -1;
    if (fclose(f) != 0) rc = -1;
    wally_bzero(blob, sizeof blob);
    if (rc != 0)
        return -1;
    if (storage_mode_write(WSEED_MODE_KEEP) != 0)
        return -1;
#endif
    char verify[WSEED_MAX_MNEMONIC];
    int mode = -1;
    int ok = storage_read_keep(verify, sizeof verify) == KEEP_OK &&
             strcmp(verify, words) == 0 &&
             storage_mode_read_checked(&mode) == 0 &&
             mode == WSEED_MODE_KEEP ? 0 : -1;
    wally_bzero(verify, sizeof verify);
    return ok;
}

// One-time upgrade from the pre-tag plaintext format, run from
// kiss_seed_load and nowhere else. Every other reader of KEEP is a
// verify-after-write, and side effects in there would fire mid commit.
//
// Deliberately NOT storage_scrub_keep, though the residue argument points that
// way. That function erases the whole partition and restores four preference
// keys; the duress gesture, the paper backup record and the usage counters are
// not among them. Erasing them is right when the owner walks away from a
// wallet and wrong when the only thing changing is the byte format of a wallet
// they are keeping. Losing the stroke that opens the real wallet is a worse
// outcome than the residue below.
//
// So the legacy plaintext stays on its page until a wipe or a new wallet takes
// the sector path. That is the same trade storage_publish_sd already records,
// and it ends for good on the encrypted lane, where the residue is ciphertext.
//
// Failure is never fatal: the words are already in the caller's buffer and
// correct, and the legacy copy is only dropped after the sealed one has been
// read back through the public path. A device that cannot upgrade still opens
// its wallet and tries again next load.
static int storage_migrate_keep(const char *words)
{
    if (!words || kiss_seed_validate(words) != 0)
        return -1;

    uint8_t blob[SDSEED_MAX_BLOB];
    size_t blen = 0;
    if (keep_seal(words, blob, &blen) != 0) {
        wally_bzero(blob, sizeof blob);
        return -1;
    }
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK) {
        wally_bzero(blob, sizeof blob);
        return -1;
    }
    int rc = nvs_set_blob(h, "wblob", blob, blen) == ESP_OK &&
             nvs_commit(h) == ESP_OK ? 0 : -1;
    nvs_close(h);
#else
    FILE *f = fopen(SEED_TMP, "wb");
    if (!f) {
        wally_bzero(blob, sizeof blob);
        return -1;
    }
    int rc = fwrite(blob, 1, blen, f) == blen ? 0 : -1;
    if (rc == 0 && fflush(f) != 0) rc = -1;
    if (rc == 0 && fsync(fileno(f)) != 0) rc = -1;
    if (fclose(f) != 0) rc = -1;
    // Host has no second key to read first, so the rename IS the switch: the
    // file holds one format or the other and never both.
    if (rc == 0 && rename(SEED_TMP, SEED_FILE) != 0) rc = -1;
    if (rc != 0) (void)remove(SEED_TMP);
#endif
    wally_bzero(blob, sizeof blob);
    if (rc != 0)
        return -1;

    // storage_read_keep prefers the sealed copy, so this reads what was just
    // written, tag and all. Only a clean readback may retire the plaintext.
    char verify[WSEED_MAX_MNEMONIC];
    rc = storage_read_keep(verify, sizeof verify) == KEEP_OK &&
         strcmp(verify, words) == 0 ? 0 : -1;
    wally_bzero(verify, sizeof verify);
    if (rc != 0)
        return -1;

#ifdef ESP_PLATFORM
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK)
        return -1;
    esp_err_t er = nvs_erase_key(h, "words");
    rc = (er == ESP_OK || er == ESP_ERR_NVS_NOT_FOUND) &&
         nvs_commit(h) == ESP_OK ? 0 : -1;
    nvs_close(h);
#endif
    return rc;
}

// ---- storage mode (see kiss_seed.h) ----
static int storage_mode_read_checked(int *out_mode)
{
    if (!out_mode)
        return -1;
#ifndef ESP_PLATFORM
    if (seed_test_fail(WSEED_TEST_FAIL_MODE_READ))
        return -1;
#endif
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    esp_err_t err = nvs_open("kiss", NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        *out_mode = WSEED_MODE_KEEP;
        return 0;
    }
    if (err != ESP_OK)
        return -1;
    uint8_t m = 0xff;
    err = nvs_get_u8(h, "smode", &m);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        *out_mode = WSEED_MODE_KEEP;
        return 0;
    }
    if (err != ESP_OK ||
        (m != WSEED_MODE_KEEP && m != WSEED_MODE_AMNESIC &&
         m != WSEED_MODE_SD))
        return -1;
    *out_mode = (int)m;
    return 0;
#else
    errno = 0;
    FILE *f = fopen(MODE_FILE, "r");
    if (!f) {
        if (errno == ENOENT) {
            *out_mode = WSEED_MODE_KEEP;
            return 0;
        }
        return -1;
    }
    int m = -1;
    char extra = 0;
    int fields = fscanf(f, "%d %c", &m, &extra);
    int close_rc = fclose(f);
    if (fields != 1 || close_rc != 0 ||
        (m != WSEED_MODE_KEEP && m != WSEED_MODE_AMNESIC &&
         m != WSEED_MODE_SD))
        return -1;
    *out_mode = m;
    return 0;
#endif
}

static int storage_mode_read(void)
{
    int mode = WSEED_MODE_INVALID;
    // A genuinely fresh store is reported as KEEP by read_checked. Corrupt or
    // unreadable metadata is a separate blocked state, never AMNESIC/fresh.
    return storage_mode_read_checked(&mode) == 0
         ? mode : WSEED_MODE_INVALID;
}

static int storage_mode_write(int mode)
{
    if (mode != WSEED_MODE_KEEP && mode != WSEED_MODE_AMNESIC &&
        mode != WSEED_MODE_SD)
        return -1;
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK)
        return -1;
    int rc = nvs_set_u8(h, "smode", (uint8_t)mode) == ESP_OK &&
             nvs_commit(h) == ESP_OK ? 0 : -1;
    nvs_close(h);
#else
    if (seed_test_fail(WSEED_TEST_FAIL_MODE_WRITE))
        return -1;
    FILE *f = fopen(MODE_TMP, "w");
    if (!f)
        return -1;
    int rc = fprintf(f, "%d", mode) > 0 ? 0 : -1;
    if (fclose(f) != 0) rc = -1;
    if (rc == 0 && rename(MODE_TMP, MODE_FILE) != 0) rc = -1;
    if (rc != 0) remove(MODE_TMP);
#endif
    int verify = -1;
    return rc == 0 &&
           storage_mode_read_checked(&verify) == 0 && verify == mode ? 0 : -1;
}

// ---- entropy quality note (see kiss_seed.h) ----
// One flag for the DEVICE, not per wallet, and that is the whole reason it is
// safe to store in the clear. The dice made one master seed; every passphrase
// wallet descends from it, so this says nothing about how many wallets exist
// and cannot become the oracle kiss_usage's fingerprint keys were.
//
// Written on every path that creates a seed, including the clean ones, so a
// flagged attempt that was abandoned and redone honestly does not leave its
// verdict behind. A whole partition erase (wipe, replace, amnesic) takes it,
// which is correct: the verdict belongs to the seed that is gone.
void kiss_seed_set_entropy_note(int v)
{
    if (v < 0 || v > 255) return;
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK)
        return;
    if (nvs_set_u8(h, "entq", (uint8_t)v) == ESP_OK)
        nvs_commit(h);
    nvs_close(h);
#else
    FILE *f = fopen(ENTQ_FILE, "w");
    if (!f) return;
    fprintf(f, "%d", v);
    fclose(f);
#endif
}

int kiss_seed_entropy_note(void)
{
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READONLY, &h) != ESP_OK)
        return 0;
    uint8_t v = 0;
    int rc = nvs_get_u8(h, "entq", &v) == ESP_OK ? (int)v : 0;
    nvs_close(h);
    return rc;
#else
    FILE *f = fopen(ENTQ_FILE, "r");
    if (!f) return 0;
    int v = 0;
    if (fscanf(f, "%d", &v) != 1) v = 0;
    fclose(f);
    return v;
#endif
}

// Same storage shape as the note above, one byte in the same namespace. A
// separate key rather than more bits in "entq" because the two answer different
// questions -- what the device thought of the draw, and where the draw came
// from -- and a device that upgrades has one of them and not the other.
void kiss_seed_set_source(int v)
{
    if (v < 0 || v > 255) return;
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK)
        return;
    if (nvs_set_u8(h, "ents", (uint8_t)v) == ESP_OK)
        nvs_commit(h);
    nvs_close(h);
#else
    FILE *f = fopen(ENTS_FILE, "w");
    if (!f) return;
    fprintf(f, "%d", v);
    fclose(f);
#endif
}

int kiss_seed_source(void)
{
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READONLY, &h) != ESP_OK)
        return WSEED_SRC_NONE;
    uint8_t v = 0;
    int rc = nvs_get_u8(h, "ents", &v) == ESP_OK ? (int)v : WSEED_SRC_NONE;
    nvs_close(h);
    return rc;
#else
    FILE *f = fopen(ENTS_FILE, "r");
    if (!f) return WSEED_SRC_NONE;
    int v = WSEED_SRC_NONE;
    if (fscanf(f, "%d", &v) != 1) v = WSEED_SRC_NONE;
    fclose(f);
    return v;
#endif
}

// SD is available whenever the card hardware is, which on this board is always.
// The seed is written to the card as an authenticated, device-key-sealed blob:
// a stolen card alone is inert (its key lives in this device's flash) and the
// device alone holds no card ciphertext. That split does not need flash
// encryption. Encryption is a separate, stronger layer that also protects the
// device key at rest, closing the device+card-together gap -- and FLASH mode,
// which stores the seed in the clear, is offered on the same firmware anyway.
// So there is no "SD unsupported" state to gate on; the predicate that used to
// express one is gone.

// Now load bearing beyond the storage note: it gates whether a wallet
// fingerprint may be written to NVS at all (kiss_usage.c, kiss_backup.c).
// Both answers therefore need host coverage — the beta lane where the record
// must NOT be written, and the encrypted lane where it is allowed and must
// still behave. Same seam convention as kiss_seed_test_fail_next above.
#ifndef ESP_PLATFORM
static int s_test_flash_lock;
void kiss_seed_test_set_flash_encrypted(int on)
{
    s_test_flash_lock = on ? KISS_FLASH_ENCRYPTED : KISS_FLASH_OFF;
}
void kiss_seed_test_set_flash_lock_state(int st) { s_test_flash_lock = st; }
#endif

// One reader for three screens and one storage gate. Each corner of the UI
// used to ask the eFuse for itself, and asked the one question the eFuse
// answers yes to on a rehearsal board as readily as on a burned one -- so the
// board the recipe says is NOT locked shut wore the calm state the burn recipe
// tells the operator to wait for. RELEASE mode is the flash fuses that close
// the cable; secure boot is the digest the bootloader is judged by. Both, or
// it is not locked.
int kiss_seed_flash_lock_state(void)
{
#ifdef ESP_PLATFORM
    if (!esp_efuse_is_flash_encryption_enabled()) return KISS_FLASH_OFF;
    if (esp_get_flash_encryption_mode() == ESP_FLASH_ENC_MODE_RELEASE
        && esp_secure_boot_enabled())
        return KISS_FLASH_LOCKED;
    return KISS_FLASH_ENCRYPTED;
#else
    return s_test_flash_lock;
#endif
}

int kiss_seed_flash_encrypted(void)
{
    return kiss_seed_flash_lock_state() >= KISS_FLASH_ENCRYPTED;
}

// SD is deliberately a separate backend instead of teaching platform_sd about
// keys. The platform sees only authenticated ciphertext; key access, BIP39
// validation and plaintext zeroization remain in the seed layer.
static int storage_read_sd_at(char *out, size_t out_len, bool as_is,
                              bool *missing)
{
    if (missing) *missing = false;
    if (!out || out_len < 2) return WSEED_ERR_INVALID;
    wally_bzero(out, out_len);
    if (platform_sd_mount() != 0) return WSEED_ERR_SD_MISSING;

    uint8_t blob[SDSEED_MAX_BLOB], key[32];
    size_t blob_len = 0;
    int rr = as_is
           ? platform_sd_read_as_is(SDSEED_FILENAME, blob, sizeof blob, &blob_len)
           : platform_sd_read(SDSEED_FILENAME, blob, sizeof blob, &blob_len);
    if (rr != 0) {
        wally_bzero(blob, sizeof blob);
        if (missing && rr == -1) *missing = true;
        return rr == -3 ? WSEED_ERR_SD_IO : WSEED_ERR_SD_CORRUPT;
    }
    if (sd_seed_device_key(key) != 0) {
        wally_bzero(blob, sizeof blob);
        wally_bzero(key, sizeof key);
        return WSEED_ERR_SD_IO;
    }
    int rc = sd_seed_open(key, blob, blob_len, out, out_len) == 0 &&
             kiss_seed_validate(out) == 0 ? WSEED_OK : WSEED_ERR_SD_CORRUPT;
    wally_bzero(blob, sizeof blob);
    wally_bzero(key, sizeof key);
    if (rc != WSEED_OK) wally_bzero(out, out_len);
    return rc;
}

// The card file as it is, first. A previous file kept beside it (an SD to SD
// replacement that was never read back) goes only once the card file opens:
// the usual recovery would remove it before the read, and a card file that
// then failed would leave nothing. Only with no card file at all does the
// usual recovery run, which finishes or rolls back an interrupted rename.
static int storage_read_sd(char *out, size_t out_len)
{
    bool missing = false;
    int rc = storage_read_sd_at(out, out_len, true, &missing);
    if (rc == WSEED_OK) {
        (void)platform_sd_drop_backup(SDSEED_FILENAME);
        return rc;
    }
    if (!missing)
        return rc;
    return storage_read_sd_at(out, out_len, false, NULL);
}

// Read the card file back and compare it with what was written: file I/O,
// MAC, decrypt, BIP39. As is, without the recovery a normal read runs first,
// because that recovery removes the previous file kept beside a present one,
// and the previous file is kept until this read succeeds. Only then does it go.
static int storage_verify_sd(const char *words, bool *sidecar_cleanup)
{
    char verify[WSEED_MAX_MNEMONIC];
    // As it is first; with no card file at all, the usual recovery, which
    // finishes a promotion a failed write left half done.
    bool missing = false;
    int vr = storage_read_sd_at(verify, sizeof verify, true, &missing);
    if (vr != WSEED_OK && missing)
        vr = storage_read_sd_at(verify, sizeof verify, false, NULL);
    int rc = vr != WSEED_OK ? vr
           : strcmp(verify, words) == 0 ? WSEED_OK : WSEED_ERR_VERIFY;
    wally_bzero(verify, sizeof verify);
    if (rc == WSEED_OK && platform_sd_drop_backup(SDSEED_FILENAME) != 0 &&
        sidecar_cleanup)
        *sidecar_cleanup = true;
    return rc;
}

// *published: the new file took the card file's name, so whatever the result,
// the card may now hold these words. keep_bak: leave the previous card file
// beside the new one until a read proves it (SD to SD replacement only; from
// any other storage the card file is not the wallet, so nothing is kept).
static int storage_write_sd(const char *words, bool *sidecar_cleanup,
                            bool *published, bool keep_bak)
{
    if (!words || kiss_seed_validate(words) != 0) return WSEED_ERR_INVALID;
    if (sidecar_cleanup) *sidecar_cleanup = false;
    if (published) *published = false;
    if (platform_sd_mount() != 0) return WSEED_ERR_SD_MISSING;

    uint8_t blob[SDSEED_MAX_BLOB], key[32];
    size_t blob_len = 0;
    int rc = WSEED_ERR_SD_IO;
    if (sd_seed_device_key(key) != 0) goto out;
    if (sd_seed_seal(key, words, blob, sizeof blob, &blob_len) != 0) goto out;
    int wr = keep_bak
           ? platform_sd_write_atomic_keep(SDSEED_FILENAME, blob, blob_len)
           : platform_sd_write_atomic(SDSEED_FILENAME, blob, blob_len);
    if (wr == PLATFORM_SD_ATOMIC_UNSURE && published)
        *published = true;          // recovery may promote it later
    if (wr < 0) goto out;
    if (published) *published = true;
    if (sidecar_cleanup && wr == PLATFORM_SD_ATOMIC_CLEANUP)
        *sidecar_cleanup = true;
    rc = storage_verify_sd(words, sidecar_cleanup);
out:
    wally_bzero(blob, sizeof blob);
    wally_bzero(key, sizeof key);
    return rc;
}

static int storage_delete_sd(void)
{
    if (platform_sd_mount() != 0) return WSEED_ERR_SD_MISSING;
    return platform_sd_delete(SDSEED_FILENAME) == 0
         ? WSEED_OK : WSEED_ERR_SD_IO;
}

// Whose seed file is on the card in the slot: CARD_MINE when it opens under
// this signer's card key, CARD_NOT when there is none or it does not open
// (the card may be another signer's, and its file that signer's only copy),
// CARD_UNSURE when it could not be read. Asked while the key is still here,
// so before any erase or key retirement.
enum { CARD_UNSURE = -1, CARD_NOT = 0, CARD_MINE = 1 };
static int card_file_owner(void)
{
    if (platform_sd_mount() != 0) return CARD_NOT;
    uint8_t blob[SDSEED_MAX_BLOB], key[32];
    char words[WSEED_MAX_MNEMONIC];
    size_t n = 0;
    const int rr = platform_sd_read_as_is(SDSEED_FILENAME, blob, sizeof blob,
                                          &n);
    int owner = rr == -1 ? CARD_NOT : CARD_UNSURE;
    if (rr == 0)
        owner = sd_seed_device_key(key) != 0 ? CARD_UNSURE
              : sd_seed_open(key, blob, n, words, sizeof words) == 0
              ? CARD_MINE : CARD_NOT;
    wally_bzero(blob, sizeof blob);
    wally_bzero(key, sizeof key);
    wally_bzero(words, sizeof words);
    return owner;
}

// A cleanup's delete: this signer's file goes, another's stays, and one
// that could not be checked stays and is reported as a cleanup left owed.
static int storage_delete_mine(int owner)
{
    if (platform_sd_mount() != 0) return WSEED_ERR_SD_MISSING;
    if (owner == CARD_UNSURE) return WSEED_ERR_SD_IO;
    return owner == CARD_MINE ? storage_delete_sd() : WSEED_OK;
}

// Take the internal copy away once the card is authoritative.
//
// This erased "words" and nothing else for as long as "words" WAS the internal
// copy. The tag migration made "wblob" the representation storage_read_keep
// actually reads, and this was not moved with it: after a move to SD the device
// still held the whole sealed seed and the nkey that opens it, while the screen
// said the internal copy was gone. The card stopped being a second factor at
// that point -- a device seized without it opened the wallet on its own.
//
// nkey goes FIRST, and it is the part that does the work. nvs_erase_key is a
// logical delete (see the note above storage_erase), so the blob stays on its
// page until a compaction that may never come; killing the key first means a
// power cut anywhere after it leaves dead ciphertext rather than live. dkey is
// deliberately left alone -- it is the only thing that can read the card this
// wallet now lives on, which is also why a whole-partition erase is wrong here.
static int storage_drop_keep_copy(void)
{
#ifdef ESP_PLATFORM
    if (sd_seed_forget_flash_key() != 0)
        return WSEED_ERR_CLEANUP;
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK)
        return WSEED_ERR_CLEANUP;
    int rc = WSEED_OK;
    // "words" is the pre-tag representation and may still be here on a device
    // that never opened its wallet after the migration; "wblob" is today's.
    // Absent is success for both: this is a promise about what is left, not
    // about what was found.
    static const char *const GONE[] = { "wblob", "words" };
    for (size_t i = 0; i < sizeof GONE / sizeof GONE[0]; i++) {
        esp_err_t er = nvs_erase_key(h, GONE[i]);
        if (er != ESP_OK && er != ESP_ERR_NVS_NOT_FOUND)
            rc = WSEED_ERR_CLEANUP;
    }
    if (rc == WSEED_OK && nvs_commit(h) != ESP_OK)
        rc = WSEED_ERR_CLEANUP;
    nvs_close(h);
    return rc;
#else
    // The host keeps the same two acts in the same order, so the tests walk
    // this path rather than a shortcut: the emulated flash key, then the
    // emulated blob. Deleting only the seed file is what let this ship.
    if (sd_seed_forget_flash_key() != 0)
        return WSEED_ERR_CLEANUP;
    if (seed_test_fail(WSEED_TEST_FAIL_SEED_REMOVE) ||
        (remove(SEED_FILE) != 0 && errno != ENOENT))
        return WSEED_ERR_CLEANUP;
    return WSEED_OK;
#endif
}

// Publish SD only after its sealed file has been written and verified. Mode
// first (its card is already verified), then the internal copy: NVS set/erase
// calls are individually durable and commit is not a transaction, so a cut
// between them leaves two copies, never zero.
static int storage_publish_sd(void)
{
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK)
        return WSEED_ERR_SD_IO;
    int rc = nvs_set_u8(h, "smode", WSEED_MODE_SD) == ESP_OK &&
             nvs_commit(h) == ESP_OK ? WSEED_OK : WSEED_ERR_SD_IO;
    nvs_close(h);
    if (rc == WSEED_OK)
        rc = storage_drop_keep_copy();
#else
    // Host state uses files rather than NVS. Publish the verified SD mode
    // first; a power cut before dropping the emulated copy leaves two copies,
    // never zero, and SD remains the authoritative one.
    int rc = storage_mode_write(WSEED_MODE_SD) == 0
           ? WSEED_OK : WSEED_ERR_SD_IO;
    if (rc == WSEED_OK)
        rc = storage_drop_keep_copy();
    (void)remove(SEED_TMP);
#endif
    int verify = -1;
    bool read_ok = storage_mode_read_checked(&verify) == 0;
#ifndef ESP_PLATFORM
    if (seed_test_fail(WSEED_TEST_FAIL_PUBLISH_READ)) read_ok = false;
#endif
    bool published = read_ok && verify == WSEED_MODE_SD;
    // Any error after SD became durable is a cleanup/uncertain-state result,
    // never permission to delete the now-authoritative card.
    if (published)
        return rc == WSEED_OK ? WSEED_OK : WSEED_ERR_CLEANUP;
    // Four results, and the caller deletes the card on only one of them:
    // SD_IO with the mode read back as something else means the mode write
    // failed before the internal copy was touched, so that copy still owns
    // the wallet. Anything else may have dropped the internal copy (OK and
    // CLEANUP both mean the mode write went through) or cannot say, so the
    // card may be the only copy: RECOVER, and the card stays.
    if (rc == WSEED_ERR_SD_IO && read_ok)
        return WSEED_ERR_SD_IO;
    return WSEED_ERR_RECOVER;
}

// ---- staged (not-yet-committed) mnemonic ----
// In KEEP mode this is the setup safety net: staged in RAM, written to flash
// only once the whole ritual finishes. In AMNESIC mode it is the wallet — it
// is never written anywhere, and kiss_seed_forget() (called from
// kiss_session_close) is what ends the session.
// A setup candidate must not overwrite the currently loaded AMNESIC wallet:
// cancelling Replace Wallet has to reveal the old session unchanged.
static char s_pending[WSEED_MAX_MNEMONIC];
static bool s_has_pending;
// Bumped by every staging and every drop of staged words, so a screen drawn
// from staged words can tell they are still the ones it showed.
static uint32_t s_stage_gen;
// The staged words were typed from a paper. Lives and dies with the staging.
static bool s_staged_typed;
// The staged words are on the card under its file name, the previous file is
// kept beside them, and no read has proved them yet (WSEED_ERR_UNVERIFIED).
static bool s_sd_unverified;
// The last commit of new words could not forget the replaced way in.
static bool s_forget_owed;
// The way in of the wallet these staged words replace is already forgotten,
// so a later try of the same commit does not forget it again.
static bool s_forgot_for_staged;
// A commit of the staged words may have landed and none has succeeded since:
// the staging must not be dropped (kiss_seed_must_keep).
static bool s_keep_staged;
// Set by commit_words with a RECOVER result when the new words may now be the
// authoritative wallet, so the replaced way in goes with it.
static bool s_recover_landed;
static char s_active_ram[WSEED_MAX_MNEMONIC];
static bool s_has_active_ram;
// A move held in RAM because its storage step was not confirmed (an erase
// that began and did not finish, a write that did not read back): the RAM
// copy is the wallet, persistence is still owed, and s_hold_from is the
// storage the move left, whose cleanup is owed with it.
static bool s_ram_is_wallet;
static int s_hold_from = -1;
// A held move toward SD that could not be confirmed may have left a
// published card copy, whatever storage it left: a finished move elsewhere
// retires it with its key.
static bool s_hold_card;
static int effective_mode(void);
static void clear_active_ram(void);

// Staged storage mode, or -1 for "no choice pending". The setup wizard asks
// KEEP vs NOTHING SAVED on its FIRST screen, before a single word of the new
// wallet exists, so that answer is staged exactly like the mnemonic is.
// Applying it on the tap erased the wallet the user still had: one BACK press
// or a power cut and the words were gone with nothing to replace them.
static int s_pending_mode = -1;

// A wallet opened from somewhere that keeps it (a seed card), held for one
// session and never written here. It sits beside whatever this device stores
// and must leave that untouched: opening it, using it, cancelling it and
// locking it all end with the stored wallet, its mode and its notes exactly as
// they were. So while it is open every path that writes a wallet refuses.
static char s_temp[WSEED_MAX_MNEMONIC];
static bool s_has_temp;

static void clear_temp(void)
{
    wally_bzero(s_temp, sizeof s_temp);
    s_has_temp = false;
}

// The staged choice is what the wizard's own screens must reflect, so it wins
// while it exists. Everywhere else there is nothing staged and this is flash.
//
// A temporary wallet answers AMNESIC: nothing about it is saved, and that is
// the answer the metadata gates (kiss_usage, kiss_payee, kiss_backup) need so
// that its fingerprint never lands in NVS either.
int kiss_seed_mode(void)
{
    if (s_has_temp)
        return WSEED_MODE_AMNESIC;
    return s_pending_mode >= 0 ? s_pending_mode : effective_mode();
}

int kiss_seed_open_temp(const char *mnemonic)
{
    if (s_has_pending || s_pending_mode >= 0)
        return WSEED_ERR_INVALID;       // setup owns the session right now
    if (kiss_seed_validate(mnemonic) != 0)
        return WSEED_ERR_INVALID;
    snprintf(s_temp, sizeof s_temp, "%s", mnemonic);
    s_has_temp = true;
    return WSEED_OK;
}

bool kiss_seed_temp_open(void)
{
    return s_has_temp;
}

void kiss_seed_drop_temp(void)
{
    clear_temp();
}

void kiss_seed_stage_mode(int mode)
{
    s_pending_mode = mode == WSEED_MODE_AMNESIC ? WSEED_MODE_AMNESIC
                   : mode == WSEED_MODE_SD      ? WSEED_MODE_SD
                                                : WSEED_MODE_KEEP;
}

int kiss_seed_set_mode(int mode)
{
    if (s_has_temp)
        return WSEED_ERR_INVALID;       // AMNESIC here would erase the stored wallet
    if (mode != WSEED_MODE_KEEP && mode != WSEED_MODE_AMNESIC &&
        mode != WSEED_MODE_SD)
        return WSEED_ERR_INVALID;
    if (mode == WSEED_MODE_SD)
        return WSEED_ERR_NO_SEED;        // use stage+commit or move_to: never label
                                         // an absent/unverified card as the wallet
    if (mode == WSEED_MODE_KEEP && storage_mode_read() == WSEED_MODE_SD)
        return kiss_seed_move_to(WSEED_MODE_KEEP);
    // Turning amnesic ON has to take the stored seed with it, otherwise the
    // screen would claim "nothing saved" while flash still held the words.
    // A failure may come after the erase began: the stored wallet may be
    // gone then too, which is what turning amnesic on asks for.
    int rc = mode == WSEED_MODE_AMNESIC
           ? storage_erase(WSEED_MODE_AMNESIC)
           : storage_mode_write(WSEED_MODE_KEEP);
    if (rc != 0)
        rc = WSEED_ERR_SD_IO;
    if (rc == 0) {
        s_pending_mode = -1;           // only publish a verified mode change
        if (mode == WSEED_MODE_AMNESIC) {
            clear_active_ram();
            kiss_usage_wipe();
            kiss_payee_wipe();
            kiss_backup_forget();    // amnesic keeps no metadata either
        }
    }
    return rc;
}

uint32_t kiss_seed_stage_gen(void) { return s_stage_gen; }
bool kiss_seed_staged_typed(void) { return s_staged_typed; }
void kiss_seed_mark_typed(void) { s_staged_typed = s_has_pending || s_has_active_ram; }

int kiss_seed_stage(const char *mnemonic)
{
    if (s_has_temp)
        return WSEED_ERR_STAGE_BUSY;
    if (kiss_seed_validate(mnemonic) != 0)
        return WSEED_ERR_INVALID;
    // The per-boot AMNESIC load has no staged storage choice. It is the active
    // wallet, not a replacement candidate. Setup always stages a mode first.
    if (s_pending_mode < 0) {
        // Which one it is comes from the mode, so a mode that cannot be
        // read refuses: staged as setup words, a boot load would outlive
        // the lock.
        int stored = -1;
        if (storage_mode_read_checked(&stored) != 0)
            return WSEED_ERR_STAGE_MODE;
        if (stored == WSEED_MODE_AMNESIC) {
            // Wiped first: shorter words written over longer ones would
            // leave the old tail in RAM past the new end.
            wally_bzero(s_active_ram, sizeof s_active_ram);
            snprintf(s_active_ram, sizeof s_active_ram, "%s", mnemonic);
            s_has_active_ram = true;
            s_staged_typed = false;
            s_stage_gen++;
            return WSEED_OK;
        }
    }
    if (s_keep_staged && s_has_pending)
        return WSEED_ERR_STAGE_BUSY;  // the words that may have landed stay
    wally_bzero(s_pending, sizeof s_pending);   // no old tail past the new end
    snprintf(s_pending, sizeof s_pending, "%s", mnemonic);
    s_has_pending = true;
    s_staged_typed = false;           // the caller says so, after this
    s_stage_gen++;
    s_sd_unverified = false;        // other words: the next commit writes them
    s_forgot_for_staged = false;
    return WSEED_OK;
}

// The ONE moment flash changes. Everything the wizard collected (the words and
// the storage mode) lands here together, or not at all.
static void clear_staged(void)
{
    wally_bzero(s_pending, sizeof s_pending);
    s_has_pending = false;
    s_staged_typed = false;
    s_stage_gen++;
    s_sd_unverified = false;
    s_keep_staged = false;
    s_pending_mode = -1;
}

static void clear_active_ram(void)
{
    wally_bzero(s_active_ram, sizeof s_active_ram);
    s_has_active_ram = false;
    s_ram_is_wallet = false;
    s_hold_from = -1;
    s_hold_card = false;
}

// The mode the wallet of this session actually lives in. A RAM copy is held
// only while it IS the wallet (AMNESIC, or a move held in RAM): every path
// that moves the wallet out of RAM clears it. So RAM is asked first, and a
// mode read that fails once can never make the RAM wallet look absent, or
// keep it alive past a lock.
static int effective_mode(void)
{
    if (s_has_active_ram)
        return WSEED_MODE_AMNESIC;
    return storage_mode_read();
}

// Hold the words as this session's wallet in RAM, after a storage step that
// may have landed or may have destroyed the stored copy. from: the storage
// the move left; the first hold's answer stands through retries.
static void hold_in_ram(const char *words, int from)
{
    if (words != s_active_ram)
        snprintf(s_active_ram, sizeof s_active_ram, "%s", words);
    s_has_active_ram = true;
    if (!s_ram_is_wallet)
        s_hold_from = from;
    s_ram_is_wallet = true;
}

static int commit_words(void)
{
    if (s_has_temp)
        return WSEED_ERR_INVALID;
    // Legacy AMNESIC load code stages+commits; the load is already the active
    // RAM wallet and committing it is intentionally a no-op.
    if (!s_has_pending)
        return effective_mode() == WSEED_MODE_AMNESIC && s_has_active_ram
             ? WSEED_OK : WSEED_ERR_NO_SEED;
    // An SD to SD file waiting for its read is checked before anything else,
    // the mode included: whatever the mode reads now, the file is in place,
    // and any other branch would write the card or drop the staging.
    if (s_sd_unverified) {
        bool sidecar_cleanup = false;
        if (storage_verify_sd(s_pending, &sidecar_cleanup) != WSEED_OK)
            return WSEED_ERR_UNVERIFIED;
        clear_staged();
        return sidecar_cleanup ? WSEED_ERR_CLEANUP : WSEED_OK;
    }
    int mode = kiss_seed_mode();
    int prior_mode = effective_mode();
    if (prior_mode == WSEED_MODE_INVALID)
        return WSEED_ERR_VERIFY;
    if (mode == WSEED_MODE_AMNESIC) {
        const int card_mine = card_file_owner();   // before the key goes
        const int er = storage_erase(WSEED_MODE_AMNESIC);
        if (er == ERASE_BEGUN) {
            // The old wallet may be gone and the staged words are the only
            // copy: they stay, for a retry that finishes the erase.
            s_recover_landed = true;
            return WSEED_ERR_RECOVER;
        }
        if (er != 0)
            return WSEED_ERR_SD_IO;
        int key_cleanup = sd_seed_forget_device_key();
        int card_cleanup = storage_delete_mine(card_mine);
        kiss_usage_forget_session();   // replacement is a different wallet
        kiss_payee_forget_session();
        snprintf(s_active_ram, sizeof s_active_ram, "%s", s_pending);
        s_has_active_ram = true;
        s_ram_is_wallet = false;       // the stored mode says AMNESIC now
        clear_staged();
        // Either deleting the card or destroying its key invalidates an old SD
        // wallet. Only report cleanup if both halves might still survive.
        return prior_mode == WSEED_MODE_SD && key_cleanup != 0 &&
               card_cleanup != WSEED_OK
             ? WSEED_ERR_CLEANUP : WSEED_OK;
    }
    if (mode == WSEED_MODE_SD) {
        bool sidecar_cleanup = false;
        bool published = false;
        int rc = storage_write_sd(s_pending, &sidecar_cleanup, &published,
                                  prior_mode == WSEED_MODE_SD);
        // SD to SD keeps one mode and one key, so a published file IS the
        // wallet now, read back or not. Staging and the previous file stay
        // until a read proves it.
        if (rc != WSEED_OK && published && prior_mode == WSEED_MODE_SD) {
            s_sd_unverified = true;
            return WSEED_ERR_UNVERIFIED;
        }
        // From any other storage the mode was never published, so the old
        // wallet still owns the device and the card file is only a
        // candidate. Take it off the card, so "nothing was saved" is true.
        if (rc != WSEED_OK && published &&
            storage_delete_sd() != WSEED_OK)
            return WSEED_ERR_ROLLBACK;
        if (rc != WSEED_OK)
            return rc;
        // Replacing one SD wallet with another already committed when the
        // authenticated atomic card replacement verified; mode/key are unchanged.
        if (prior_mode == WSEED_MODE_SD) {
            clear_staged();
            return sidecar_cleanup ? WSEED_ERR_CLEANUP : WSEED_OK;
        }
        rc = storage_publish_sd();
        if (rc == WSEED_ERR_RECOVER) {
            // The mode cannot be confirmed and the internal copy may be gone,
            // so the card may be the only copy: it stays, and so do the
            // staged words, for a retry that writes the same words again.
            s_recover_landed = true;
            return rc;
        }
        if (rc == WSEED_ERR_CLEANUP) {
            clear_staged();
            if (prior_mode == WSEED_MODE_AMNESIC) {
                clear_active_ram();       // first: the flushes ask the mode
                kiss_usage_persist_session();
                kiss_payee_persist_session();
            }
            return rc;
        }
        if (rc != WSEED_OK) {
            int cleanup = storage_delete_sd();
            if (cleanup != WSEED_OK) return WSEED_ERR_ROLLBACK;
            return rc;
        }
        clear_staged();
        if (prior_mode == WSEED_MODE_AMNESIC) {
            clear_active_ram();       // first: the flushes ask the mode
            kiss_usage_persist_session();
            kiss_payee_persist_session();
        }
        return sidecar_cleanup ? WSEED_ERR_CLEANUP : WSEED_OK;
    }
    // Ask BEFORE the write whether there was a wallet here at all, because
    // after it the answer is always yes. prior_mode is not enough on its own:
    // storage_mode_read reports a factory-fresh store as KEEP (it says so), so
    // gating the scrub on the mode alone would erase the partition during
    // first-time setup, when there is nothing to scrub and the only wallet on
    // the device is the one being written.
    bool had_prior_words = false;
    if (prior_mode == WSEED_MODE_KEEP) {
        char prev[WSEED_MAX_MNEMONIC];
        // A prior seed that fails its tag is still residue on the page, so it
        // still has to be scrubbed. Only an empty slot means nothing to erase.
        had_prior_words = storage_read_keep(prev, sizeof prev) != KEEP_ABSENT;
        wally_bzero(prev, sizeof prev);
    }
    int rc = storage_write_keep(s_pending);
    if (rc != WSEED_OK && rc != WSEED_ERR_CLEANUP) {
        // VERIFY on a REPLACEMENT is the same shape as a failed scrub and was
        // missed. storage_write_keep sets "wblob" and commits BEFORE it reads
        // back, so by the time the readback fails the previous wallet's blob
        // has already been overwritten -- the old words are unreadable and the
        // new ones exist only in staging. Answering that by discarding is a
        // total loss, on exactly the shape RECOVER was added for.
        //
        // Only VERIFY, and only with a prior wallet. An earlier failure never
        // reached the write, so the old wallet is intact and staging is safe to
        // drop; and with no prior wallet nothing was destroyed.
        //
        // Not only on a replacement: VERIFY here always means the write went
        // through first, so on a first setup, from AMNESIC or from SD the new
        // blob may be there too, and "nothing was saved" would be false. The
        // one case it cannot be the wallet is SD to KEEP failing before the
        // mode moved off SD; the staging is kept there as well, and the card
        // still opens the old wallet.
        if (rc == WSEED_ERR_VERIFY) {
            s_recover_landed = !(prior_mode == WSEED_MODE_SD &&
                                 storage_mode_read() == WSEED_MODE_SD);
            return WSEED_ERR_RECOVER;
        }
        return rc;   // still staged, but the caller decides: the setup login
                     // discards it rather than hold an unsaved mnemonic in RAM
    }
    int result = rc;
    if (had_prior_words) {
        // One KEEP wallet just replaced another, so the previous mnemonic is
        // sitting on an NVS page that was only logically overwritten. Scrub it.
        //
        // Only this transition. From SD, storage_write_keep above is mid
        // handover and erasing would take dkey with it; from AMNESIC there was
        // never anything in flash to scrub.
        //
        // A scrub that could not erase reports success on purpose: the wallet
        // is committed and verified either way, and returning anything nonzero
        // here would send fp_tap_cb into kiss_seed_discard() on a wallet that
        // is already durable.
        // -1 from the scrub is its one narrow meaning: the partition WAS erased
        // and the mnemonic could not be put back. Reported as SD_IO, which the
        // setup login answers by discarding the staging -- and at that instant
        // the staged copy is the only one left anywhere. The distinct code is
        // what lets the caller keep it.
        if (storage_scrub_keep(s_pending) != 0) {
            s_recover_landed = true;
            return WSEED_ERR_RECOVER;
        }
        // On device the erase above was the whole NVS partition, so it already
        // took the receive-index history and the paper-check marks with it. Say
        // it explicitly so the host build ends up in the SAME state: otherwise
        // the simulator would show a replacement wallet wearing the replaced
        // one's green "paper checked", which is the exact lie this row exists
        // to avoid. A replacement is a different wallet, as the AMNESIC branch
        // above already says.
        kiss_usage_wipe();
        kiss_payee_wipe();
        kiss_backup_forget();
        // The way in went with it too (kiss_seed_commit says so for every
        // commit): "gwown" is deliberately outside KEEP_KEYS.
    }
    if (prior_mode == WSEED_MODE_SD) {
        int card_cleanup = storage_delete_mine(card_file_owner());
        int key_cleanup = sd_seed_forget_device_key();
        if (card_cleanup != WSEED_OK || key_cleanup != 0)
            result = WSEED_ERR_CLEANUP;
    }
    clear_staged();
    if (prior_mode == WSEED_MODE_AMNESIC) {
        clear_active_ram();       // first: the flushes ask the mode
        kiss_usage_persist_session();
        kiss_payee_persist_session();
    }
    return result;
}

// Every commit of new words, whatever the storage on either side: the word and
// the YubiKey record belong to the words they replaced, and a way in to a
// wallet that is gone must go with it. One place, so no path (an early return
// that already reports a cleanup, AMNESIC to KEEP) can skip it. Moving the
// same words between storages is kiss_seed_move_to, which keeps them. A
// failure is reported as a cleanup: the new wallet is committed either way.
//
// A commit "may have landed" when the new words may now be the wallet: OK,
// CLEANUP, UNVERIFIED, or a RECOVER that says so. Once one has, the staging
// is kept through every later result until a commit succeeds, so no failure
// on a retry (a mode that no longer reads, a card that went missing) can be
// answered by dropping it.
//
// The forget runs once per staged candidate, the first time it may have
// landed. One that fails is owed: kiss_seed_forget_owed for setup, and
// written to flash for kiss_seed_settle_owed in case setup never gets there.
static bool owed_stored(void);
static void owed_store(bool owed);

int kiss_seed_commit(void)
{
    const bool new_words = s_has_pending && !s_has_temp;
    s_recover_landed = false;
    int rc = commit_words();
    if (rc == WSEED_ERR_RECOVER || rc == WSEED_ERR_UNVERIFIED)
        s_keep_staged = s_has_pending;
    else if (rc != WSEED_OK && rc != WSEED_ERR_CLEANUP &&
             s_keep_staged && s_has_pending)
        rc = WSEED_ERR_RECOVER;
    const bool landed = rc == WSEED_OK || rc == WSEED_ERR_CLEANUP ||
                        rc == WSEED_ERR_UNVERIFIED ||
                        (rc == WSEED_ERR_RECOVER && s_recover_landed);
    if (new_words && landed && !s_forgot_for_staged) {
        if (kiss_duress_forget() == 0) {
            s_forgot_for_staged = true;
            s_forget_owed = false;
            if (owed_stored()) owed_store(false);
        } else {
            s_forget_owed = true;
            owed_store(true);
            if (rc == WSEED_OK)
                rc = WSEED_ERR_CLEANUP;
        }
    }
    return rc;
}

bool kiss_seed_must_keep(void)
{
    return s_keep_staged && s_has_pending;
}

bool kiss_seed_unconfirmed(void)
{
    return s_ram_is_wallet && s_has_active_ram;
}

int kiss_seed_keep_active(void)
{
    if (!s_has_active_ram || s_has_pending || s_has_temp)
        return -1;
    snprintf(s_pending, sizeof s_pending, "%s", s_active_ram);
    s_has_pending = true;
    s_pending_mode = WSEED_MODE_AMNESIC;
    s_sd_unverified = false;
    s_keep_staged = true;
    s_forgot_for_staged = true;     // the commit that saved them did that
    clear_active_ram();
    return 0;
}

int kiss_seed_forget_owed(void)
{
    const bool stored = owed_stored();
    if (!s_forget_owed && !stored)
        return 0;
    // Once: a later call must not erase a word written after this one.
    s_forget_owed = false;
    if (stored) owed_store(false);
    if (kiss_duress_forget() != 0)
        return -1;
    s_forgot_for_staged = true;
    return 0;
}

void kiss_seed_settle_owed(void)
{
    if (s_forget_owed || !owed_stored())
        return;                     // none, or this boot's setup holds it
    owed_store(false);
    (void)kiss_duress_forget();
}

// The owed forget, kept where a power cut cannot take it. Absent means none.
static bool owed_stored(void)
{
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READONLY, &h) != ESP_OK)
        return false;
    uint8_t v = 0;
    esp_err_t er = nvs_get_u8(h, "wfowed", &v);
    nvs_close(h);
    return er == ESP_OK && v != 0;
#else
    return access(OWED_FILE, F_OK) == 0;
#endif
}

static void owed_store(bool owed)
{
#ifdef ESP_PLATFORM
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK)
        return;
    if (owed) (void)nvs_set_u8(h, "wfowed", 1);
    else      (void)nvs_erase_key(h, "wfowed");
    (void)nvs_commit(h);
    nvs_close(h);
#else
    if (owed) {
        FILE *f = fopen(OWED_FILE, "w");
        if (f) fclose(f);
    } else {
        (void)remove(OWED_FILE);
    }
#endif
}

// Backing out of setup, at any step, for any reason. Nothing was written yet,
// so this only has to drop what is held in RAM: the words AND the storage-mode
// answer, which reverts kiss_seed_mode() to whatever flash still says.
#ifndef ESP_PLATFORM
void kiss_seed_test_reboot(void)
{
    clear_staged();
    clear_active_ram();
    clear_temp();
    s_forget_owed = false;
    s_forgot_for_staged = false;
    s_recover_landed = false;
}
#endif

void kiss_seed_discard(void)
{
    if (kiss_seed_must_keep())
        return;                     // the words may be the wallet now
    clear_staged();
}

// ---- API ----
int kiss_seed_exists(void)
{
    if (s_has_temp || s_has_pending)
        return 1;
    int mode = effective_mode();
    // A configured SD wallet still exists when its card is in the user's
    // pocket. Returning false here would send boot into first-time setup and
    // make "missing second factor" look like "no wallet".
    if (mode == WSEED_MODE_SD)
        return 1;
    if (mode == WSEED_MODE_INVALID)
        return 1;                       // blocked metadata, never first-time setup
    if (mode == WSEED_MODE_AMNESIC)
        return s_has_active_ram ? 1 : 0;
    if (mode != WSEED_MODE_KEEP)
        return 0;
    // Same reasoning as the SD case above: a seed whose tag fails is a wallet
    // this device cannot currently open, not an empty device. Answering 0 here
    // would drop the owner into first-time setup on top of it.
    char tmp[WSEED_MAX_MNEMONIC];
    int rc = storage_read_keep(tmp, sizeof tmp) != KEEP_ABSENT ? 1 : 0;
    wally_bzero(tmp, sizeof tmp);
    return rc;
}

int kiss_seed_validate(const char *mnemonic)
{
    if (!mnemonic || !mnemonic[0])
        return -1;
    return bip39_mnemonic_validate(NULL, mnemonic) == WALLY_OK ? 0 : -1;
}

int kiss_seed_store(const char *mnemonic)
{
    if (s_has_temp)
        return -1;
    if (kiss_seed_validate(mnemonic) != 0)
        return -1;
    return storage_write_keep(mnemonic);
}

int kiss_seed_load(char *out, size_t out_len)
{
    if (!out || out_len < 2)
        return WSEED_ERR_INVALID;
    wally_bzero(out, out_len);
    if (s_has_temp) {
        size_t n = strlen(s_temp);
        if (n >= out_len)
            return WSEED_ERR_INVALID;
        memcpy(out, s_temp, n + 1);
        return WSEED_OK;
    }
    if (s_has_pending) {               // staged setup: derive before it's flashed
        size_t n = strlen(s_pending);
        if (n >= out_len)
            return WSEED_ERR_INVALID;
        memcpy(out, s_pending, n + 1);
        return WSEED_OK;
    }
    int mode = effective_mode();
    if (mode == WSEED_MODE_AMNESIC) {
        if (!s_has_active_ram)
            return WSEED_ERR_NO_SEED;
        size_t n = strlen(s_active_ram);
        if (n >= out_len)
            return WSEED_ERR_INVALID;
        memcpy(out, s_active_ram, n + 1);
        return WSEED_OK;
    }
    if (mode == WSEED_MODE_SD)
        return storage_read_sd(out, out_len);
    if (mode == WSEED_MODE_INVALID)
        return WSEED_ERR_VERIFY;
    if (mode != WSEED_MODE_KEEP)
        return WSEED_ERR_NO_SEED;
    int rc = storage_read_keep(out, out_len);
    if (rc == KEEP_BAD)
        return WSEED_ERR_SD_CORRUPT;    // altered or half written, not missing
    if (rc != KEEP_OK)
        return WSEED_ERR_NO_SEED;
    if (s_keep_legacy)
        (void)storage_migrate_keep(out);
    return WSEED_OK;
}

int kiss_seed_wipe(void)
{
    clear_temp();
    clear_staged();
    clear_active_ram();
    kiss_usage_wipe();
    kiss_payee_wipe();
    kiss_backup_forget();          // the paper check was about THAT wallet

    // Best effort on the card, but absence cannot block a wipe: destroying the
    // device key below permanently invalidates a card that is elsewhere.
    // Only this signer's file: the card in the slot may be another's.
    if (platform_sd_mount() == 0 && card_file_owner() == CARD_MINE)
        (void)platform_sd_delete(SDSEED_FILENAME);

    // Device: whole-partition erase physically removes words AND dkey. Host:
    // storage_erase handles seed/mode and the explicit helper removes its key
    // file. Calling the helper on device too verifies the post-erase state.
    if (storage_erase(WSEED_MODE_KEEP) != 0)
        return WSEED_ERR_SD_IO;
    if (sd_seed_forget_device_key() != 0)
        return WSEED_ERR_SD_IO;
    // A leftover sealed file is cryptographically erased with its only key.
    // Do not tell Settings that the wallet survived a successful key wipe.
    return WSEED_OK;
}

void kiss_seed_forget(void)
{
    clear_temp();                      // a temporary wallet ends with its session
    // During Replace Wallet, closing a failed candidate session must not erase
    // the pre-existing AMNESIC wallet. The candidate is discarded separately.
    // Decided in RAM: a held RAM copy is the session's wallet, whatever a
    // mode read says, and a lock ends it.
    if (s_has_active_ram && !s_has_pending)
        clear_active_ram();
    kiss_usage_forget_session();
    kiss_payee_forget_session();
}

int kiss_seed_move_to(int mode)
{
    if (mode != WSEED_MODE_KEEP && mode != WSEED_MODE_AMNESIC &&
        mode != WSEED_MODE_SD)
        return WSEED_ERR_INVALID;

    if (s_has_pending || s_has_temp)
        return WSEED_ERR_INVALID;       // setup owns the staged candidate, or the
                                        // loaded wallet is not the stored one
    int source = effective_mode();
    // An erase into AMNESIC that never finished is run again on request.
    if (source == mode && !(mode == WSEED_MODE_AMNESIC && s_ram_is_wallet))
        return WSEED_OK;
    if (source != WSEED_MODE_KEEP && source != WSEED_MODE_AMNESIC &&
        source != WSEED_MODE_SD)
        return WSEED_ERR_INVALID;
    // The storage whose cleanup a finished move owes: the source, or for a
    // move held in RAM, the storage that move left.
    const bool held = s_ram_is_wallet && s_has_active_ram;
    const int from = held && s_hold_from >= 0 ? s_hold_from : source;
    const bool card_owed = from == WSEED_MODE_SD || (held && s_hold_card);

    char words[WSEED_MAX_MNEMONIC], verify[WSEED_MAX_MNEMONIC];
    int rc = kiss_seed_load(words, sizeof words);
    if (rc != WSEED_OK) {
        wally_bzero(words, sizeof words);
        // VERIFY from the load is a mode it could not read, before anything
        // was written: a plain failure, not a copy that did not verify.
        return rc == WSEED_ERR_VERIFY ? WSEED_ERR_SD_IO : rc;
    }
    if (kiss_seed_validate(words) != 0) {
        wally_bzero(words, sizeof words);
        return source == WSEED_MODE_SD ? WSEED_ERR_SD_CORRUPT
                                      : WSEED_ERR_VERIFY;
    }

    if (mode == WSEED_MODE_KEEP) {
        // Destination NVS writes words+KEEP in one commit. Only after a
        // byte-for-byte readback may the SD source and its device key go.
        rc = storage_write_keep(words);
        if (rc == WSEED_ERR_VERIFY) {
            // Written, and not read back: KEEP may hold the words now, and
            // from SD the card is still there, from AMNESIC the RAM copy. The
            // words stay loaded as this session's wallet; the source is left
            // as it is, and the move can be tried again.
            hold_in_ram(words, source);
            rc = WSEED_ERR_RECOVER;
            goto out;
        }
        if (rc != WSEED_OK) {
            // CLEANUP can mean KEEP committed despite a reported metadata
            // failure. Inspect and verify before deciding which source owns it.
            if (rc != WSEED_ERR_CLEANUP ||
                storage_mode_read() != WSEED_MODE_KEEP ||
                storage_read_keep(verify, sizeof verify) != KEEP_OK ||
                strcmp(verify, words) != 0)
                goto out;
            wally_bzero(verify, sizeof verify);
        }
        int committed_with_cleanup = rc == WSEED_ERR_CLEANUP;
        rc = storage_read_keep(verify, sizeof verify) == KEEP_OK &&
             strcmp(verify, words) == 0 ? WSEED_OK : WSEED_ERR_VERIFY;
        wally_bzero(verify, sizeof verify);
        if (rc != WSEED_OK) {
            hold_in_ram(words, source); // as above: written, not confirmed
            rc = WSEED_ERR_RECOVER;
            goto out;
        }

        if (card_owed) {
            int cleanup = storage_delete_mine(card_file_owner());
            // Whether or not the card can be cleaned, forgetting its key makes
            // a leftover sealed file useless while KEEP remains verified.
            if (sd_seed_forget_device_key() != 0 ||
                cleanup != WSEED_OK)
                rc = WSEED_ERR_CLEANUP;
        }
        if (source == WSEED_MODE_AMNESIC) {
            clear_active_ram();       // first: the flushes ask the mode
            kiss_usage_persist_session();
            kiss_payee_persist_session();
        }
        if (committed_with_cleanup) rc = WSEED_ERR_CLEANUP;
        goto out;
    }

    if (mode == WSEED_MODE_SD) {
        // Sealed destination first, including decrypt+MAC+BIP39+byte compare.
        bool sidecar_cleanup = false;
        bool published = false;
        // Held in RAM, the card may already be the only durable copy (a
        // publish that could not be confirmed): read it first, and when it
        // already holds these words, publish it as it is.
        bool on_card = false;
        if (held) {
            on_card = storage_read_sd(verify, sizeof verify) == WSEED_OK &&
                      strcmp(verify, words) == 0;
            wally_bzero(verify, sizeof verify);
        }
        if (on_card) {
            rc = WSEED_OK;
            published = true;
        } else {
            rc = storage_write_sd(words, &sidecar_cleanup, &published, false);
        }
        if (rc != WSEED_OK) {
            // The source still owns the wallet: a card file that did not
            // read back is only a candidate, and comes off the card. Not
            // while held: the source may be gone, and the card the only copy.
            if (published && held) {
                s_hold_card = true;
                rc = WSEED_ERR_RECOVER;
            } else if (published && storage_delete_sd() != WSEED_OK)
                rc = WSEED_ERR_ROLLBACK;
            goto out;
        }
        rc = storage_publish_sd();
        if (rc == WSEED_ERR_RECOVER) {
            // The mode cannot be confirmed and the internal copy may be gone,
            // so the card may be the only copy: it stays, and the words stay
            // loaded as this session's wallet until the move is confirmed.
            hold_in_ram(words, source);
            s_hold_card = true;
            s_pending_mode = -1;
            goto out;
        }
        if (rc == WSEED_ERR_CLEANUP) {
            // SD is already the durable mode. Keep its verified card and clear
            // an AMNESIC source; the caller must report the leftover old copy.
            if (source == WSEED_MODE_AMNESIC) {
                clear_active_ram();       // first: the flushes ask the mode
                kiss_usage_persist_session();
                kiss_payee_persist_session();
            }
            s_pending_mode = -1;
            goto out;
        }
        if (rc != WSEED_OK && held) {
            s_hold_card = true;
            rc = WSEED_ERR_RECOVER;     // as above: the card stays
            goto out;
        }
        if (rc != WSEED_OK) {
            // KEEP/AMNESIC is still authoritative. Remove the uncommitted card
            // copy if possible; failure means two copies, never zero.
            int cleanup = storage_delete_sd();
            if (cleanup != WSEED_OK) rc = WSEED_ERR_ROLLBACK;
            goto out;
        }
        if (source == WSEED_MODE_AMNESIC) {
            clear_active_ram();       // first: the flushes ask the mode
            kiss_usage_persist_session();
            kiss_payee_persist_session();
        }
        s_pending_mode = -1;
        if (sidecar_cleanup) rc = WSEED_ERR_CLEANUP;
        goto out;
    }

    // Destination AMNESIC is the validated RAM copy. Publish it before erasing
    // persistence, then physically erase NVS (including dkey). If the source
    // was SD, delete its now-unreadable ciphertext afterwards.
    snprintf(s_active_ram, sizeof s_active_ram, "%s", words);
    s_has_active_ram = true;
    s_pending_mode = -1;
    const int card_mine = card_file_owner();      // before the key goes
    int er = storage_erase(WSEED_MODE_AMNESIC);
    // Once begun, the erase is finished rather than undone: the words are
    // in RAM, and the stored copy may already be gone. That stays true
    // whatever a later try returns, including one that fails before its own
    // erase, and so does a RAM copy already held from an earlier try.
    const bool begun = er == ERASE_BEGUN || s_ram_is_wallet;
    if (er == ERASE_BEGUN)
        er = storage_erase(WSEED_MODE_AMNESIC);
    if (er != 0 && (begun || er == ERASE_BEGUN)) {
        // Unfinished. The RAM copy stays as the wallet of this session,
        // whatever the mode reads; the move is not confirmed.
        hold_in_ram(s_active_ram, source);
        rc = WSEED_ERR_RECOVER;
        goto out;
    }
    if (er == 0)
        s_ram_is_wallet = false;        // the stored mode says AMNESIC now
    if (er != 0) {
        clear_active_ram();
        rc = WSEED_ERR_SD_IO;
        goto out;
    }
    if (sd_seed_forget_device_key() != 0) {
        rc = WSEED_ERR_CLEANUP;
        goto out;
    }
    if (from == WSEED_MODE_SD) {
        int cleanup = storage_delete_mine(card_mine);
        if (cleanup != WSEED_OK && cleanup != WSEED_ERR_SD_MISSING)
            rc = WSEED_ERR_CLEANUP;
        else
            rc = WSEED_OK;
    } else {
        // Remove a stale card file of this signer's from an earlier cleanup
        // failure; a missing card is fine because its key has just been
        // destroyed.
        int cleanup = storage_delete_mine(card_mine);
        rc = cleanup == WSEED_ERR_SD_IO ? WSEED_ERR_CLEANUP : WSEED_OK;
    }
out:
    wally_bzero(words, sizeof words);
    wally_bzero(verify, sizeof verify);
    return rc;
}

int kiss_seed_from_entropy(const uint8_t *entropy, size_t len,
                             char *out, size_t out_len)
{
    if (!entropy || !out || (len != 16 && len != 32))
        return -1;
    char *words = NULL;
    if (bip39_mnemonic_from_bytes(NULL, entropy, len, &words) != WALLY_OK || !words)
        return -1;
    int rc = -1;
    if (strlen(words) + 1 <= out_len) {
        strcpy(out, words);
        rc = 0;
    }
    wally_free_string(words);
    return rc;
}

// ---- QR seed import (see kiss_seed.h) ----
// ---- degenerate entropy ----
// The byte shapes that cannot be an accident of a real generator: every byte
// the same value (00.., ff.., aa..), or fewer than a tenth of the bits set
// either way. Deliberately narrow. Real 128/256 bits has no chance of tripping
// it, so a false refusal here would be a bug and not a tuning question.
static int entropy_degenerate(const uint8_t *e, size_t len)
{
    unsigned same = 0, bits = 0;
    for (size_t i = 0; i < len; i++) {
        if (e[i] == e[0]) same++;
        for (uint8_t b = e[i]; b; b &= (uint8_t)(b - 1)) bits++;
    }
    return (same == len || bits < len || bits > len * 8 - len) ? 1 : 0;
}

// THE ONE VECTOR THIS DEVICE TAKES ANYWAY, in every build.
//
// The degenerate gate refuses seeds that carry no secret, and it is right to:
// "abandon" x11 + about is on every BIP39 page there is. But the gate also
// made the device untestable against its own fixtures -- every PSBT the test
// emitter produces is derived from that seed, so a signer that cannot hold it
// cannot verify a single one of them on hardware, and the sign flow is the one
// flow no simulator can prove.
//
// Compared as a STRING, and that is the whole design: judging it by entropy
// would be a threshold somebody widens by accident. Every other degenerate set
// -- 32 zero bytes, the 0x80 vector, a phrase of one repeated word -- is
// refused exactly as before. This hole is one seed wide and cannot grow
// without somebody typing a second literal here.
//
// The owner asked for this in the shipped firmware rather than behind a build
// flag, twice, having been told what the seed is worth. Anyone restoring it is
// holding a wallet the whole internet can spend from, which is the correct and
// intended use: a test wallet, on testnet, funded with nothing.
bool kiss_seed_is_test_vector(const char *mnemonic)
{
    static const char *TV =
        "abandon abandon abandon abandon abandon abandon "
        "abandon abandon abandon abandon abandon about";
    return mnemonic && strcmp(mnemonic, TV) == 0;
}

int kiss_seed_degenerate(const char *mnemonic)
{
    const int r = kiss_seed_degenerate_checked(mnemonic);
    return r < 0 ? 0 : r;         // not judged: this function's callers validate first
}

int kiss_seed_degenerate_checked(const char *mnemonic)
{
    if (kiss_seed_is_test_vector(mnemonic))
        return 0;                 // a test build, and this exact seed only
    if (!mnemonic || !mnemonic[0])
        return -1;
    uint8_t ent[32];
    size_t n = 0;
    if (bip39_mnemonic_to_bytes(NULL, mnemonic, ent, sizeof ent, &n) != WALLY_OK) {
        wally_bzero(ent, sizeof ent);
        return -1;                // not judged, whatever the reason
    }
    // Every BIP39 length is judged: 12, 15, 18, 21 and 24 words. The vendored
    // libwally also decodes 27 and 30 word phrases, which no signer makes and
    // whose entropy does not fit here; those, like anything else not judged,
    // answer -1, so a path that takes words refuses them.
    if (n != 16 && n != 20 && n != 24 && n != 28 && n != 32) {
        wally_bzero(ent, sizeof ent);
        return -1;
    }
    int bad = 0;
    {
        bad = entropy_degenerate(ent, n);
        if (!bad) {
            // BIP39's encoding run backwards. The first (words - 1) indices are
            // 11 bit slices of the entropy alone and never reach the checksum
            // bits, so this is exactly the set of words the owner chose --
            // which is what the blind draw judges too, before its checksum word
            // joins and makes every set look finished (kiss_cards_q.h). Judging
            // all of them instead would let the canonical "abandon" x11 + about
            // read as a set with one different word in it, which is the one
            // vector this has to keep refusing.
            unsigned words = (unsigned)(n * 3 / 4);      // 16 -> 12 ... 32 -> 24
            uint16_t idx[WC_MAX];
            for (unsigned i = 0; i + 1 < words; i++) {
                unsigned bit = i * 11, v = 0;
                for (unsigned k = 0; k < 11; k++, bit++)
                    v = (v << 1) | ((ent[bit >> 3] >> (7 - (bit & 7))) & 1u);
                idx[i] = (uint16_t)v;
            }
            kiss_cards_q_t q;
            kiss_cards_judge(idx, words - 1, &q);
            bad = (q.flags & WC_F_DEGEN) ? 1 : 0;
            wally_bzero(idx, sizeof idx);
        }
    }
    wally_bzero(ent, sizeof ent);
    return bad;
}

int kiss_seed_from_plaintext(const char *data, size_t len, char *out, size_t out_len)
{
    if (out && out_len) out[0] = 0;      // never leave a stale value behind
    if (!data || !out || out_len < 2 || len == 0)
        return -1;

    // Raw entropy, no encoding at all: what Krux seals, and what this signer
    // seals. 16 and 32 are also the two lengths kef_sniff refuses outright, so
    // an envelope can never arrive here claiming to be its own plaintext.
    if (len == 16 || len == 32) {
        if (kiss_seed_from_entropy((const uint8_t *)data, len, out, out_len) != 0)
            goto fail;
        goto degen;                      // built from entropy: the checksum is ours
    }

    // A text mnemonic, which Krux can seal instead of the entropy. Trimmed, so
    // a trailing newline does not turn into a failed wordlist lookup.
    {
        const char *b = data, *e = data + len;
        while (b < e && (*b == ' ' || *b == '\n' || *b == '\r' || *b == '\t')) b++;
        while (e > b && (e[-1] == ' ' || e[-1] == '\n' || e[-1] == '\r' ||
                         e[-1] == '\t' || e[-1] == 0)) e--;
        size_t n = (size_t)(e - b);
        if (n == 0 || n + 1 > out_len)
            goto fail;
        memcpy(out, b, n);
        out[n] = 0;
        if (kiss_seed_validate(out) != 0)
            goto fail;
    }

degen:
    // One gate, both shapes. Every other seed route in this device passes its
    // entropy through a health check first (camera floor and novelty, dice
    // histogram and period, the blind draw's judge). A sealed backup gets the
    // same treatment on the way out of the envelope: 32 zero bytes, or the
    // "abandon" vector every BIP39 page prints, would otherwise become a real,
    // funded-if-you-fund-it wallet with nothing said.
    //
    // It is the owner's own backup, so this is a footgun rather than an attack,
    // and it refuses rather than warns for the same reason the dice do: there
    // is nothing on the other side of the warning worth keeping.
    // Judged, and clean: a decode that failed here is not a pass.
    if (kiss_seed_degenerate_checked(out) != 0)
        goto fail;
    return 0;
fail:
    wally_bzero(out, out_len);
    return -1;
}

// ---- wordlist access ----
int kiss_seed_word(int index, const char **out)
{
    if (!out || index < 0 || index >= BIP39_WORDLIST_LEN)
        return -1;
    struct words *wl = NULL;
    if (bip39_get_wordlist(NULL, &wl) != WALLY_OK)
        return -1;
    char *w = NULL;
    if (bip39_get_word(wl, (size_t)index, &w) != WALLY_OK || !w)
        return -1;
    // libwally allocates a copy; the wordlist itself is static. Keep a tiny
    // ring of copies so callers get stable pointers without managing frees.
    static char ring[8][12];
    static int ri;
    snprintf(ring[ri], sizeof ring[ri], "%s", w);
    wally_free_string(w);
    *out = ring[ri];
    ri = (ri + 1) & 7;
    return 0;
}

// ---- pen slips (see kiss_seed.h) ----
int kiss_seed_slips(const char *mnemonic, kiss_slip_t out[], int max)
{
    return kiss_seed_slips_from(mnemonic, 0, out, max);
}

int kiss_seed_slips_from(const char *mnemonic, int skip, kiss_slip_t out[], int max)
{
    if (!mnemonic || (max > 0 && !out) || skip < 0)
        return -1;
    // The words are copied out, so every exit after the first copy runs
    // through `out:` and its wipe, a refusal as much as an answer.
    char w[24][12];
    char m[WSEED_MAX_MNEMONIC];
    int n = 0, found = -1;
    for (const char *p = mnemonic; *p;) {
        while (*p == ' ') p++;
        if (!*p) break;
        size_t l = 0;
        while (p[l] && p[l] != ' ') l++;
        if (n == 24 || l >= sizeof w[0]) goto out;
        memcpy(w[n], p, l);
        w[n][l] = 0;
        n++;
        p += l;
    }
    if (n != 12 && n != 24)
        goto out;
    for (int i = 0; i < n; i++) {
        bool on = false;
        for (int k = 0; k < BIP39_WORDLIST_LEN && !on; k++)
            on = !strcmp(w[i], bip39_get_word_by_index(NULL, (size_t)k));
        if (!on) goto out;
    }
    // Each word, each of its twins: rebuild the mnemonic with that one word
    // swapped in and let the real validator judge the checksum.
    found = 0;
    for (int i = 0; i < n; i++) {
        for (int k = 0; k < BIP39_WORDLIST_LEN; k++) {
            const char *t = bip39_get_word_by_index(NULL, (size_t)k);
            if (!t || !kiss_lookalike(w[i], t)) continue;
            size_t o = 0;
            for (int j = 0; j < n && o < sizeof m; j++)
                o += (size_t)snprintf(m + o, sizeof m - o, "%s%s",
                                      j ? " " : "", j == i ? t : w[j]);
            if (o >= sizeof m) continue;
            if (bip39_mnemonic_validate(NULL, m) != WALLY_OK) continue;
            if (found >= skip && found - skip < max) {
                out[found - skip].pos = (uint8_t)i;
                out[found - skip].word = (uint16_t)k;
            }
            found++;
        }
    }
out:
    wally_bzero(m, sizeof m);
    wally_bzero(w, sizeof w);
    return found;
}

// ---- the seed words' mistakes, found by the fingerprint (see kiss_seed.h) ----
static int word_index(const char *w)
{
    for (int k = 0; k < BIP39_WORDLIST_LEN; k++) {
        const char *t = bip39_get_word_by_index(NULL, (size_t)k);
        if (t && !strcmp(t, w)) return k;
    }
    return -1;
}

// The BIP39 checksum straight from the indices: no string, no lookup.
// 1 the checksum holds, 0 it does not, -1 the hash itself failed: a
// candidate that could not be judged is not a candidate that failed.
static int idx_checksum(const uint16_t *idx, int n)
{
    uint8_t b[33] = {0}, h[SHA256_LEN];
    for (int i = 0; i < n; i++)
        for (int k = 0; k < 11; k++) {
            const int pos = i * 11 + k;
            if ((idx[i] >> (10 - k)) & 1)
                b[pos >> 3] |= (uint8_t)(0x80u >> (pos & 7));
        }
    const size_t ent = n == 24 ? 32 : 16;
    const unsigned cs = n == 24 ? 8 : 4;
    int ok = wally_sha256(b, ent, h, sizeof h) != WALLY_OK ? -1
           : (h[0] >> (8 - cs)) == (b[ent] >> (8 - cs));
    wally_bzero(b, sizeof b);
    wally_bzero(h, sizeof h);
    return ok;
}

static int idx_words(const uint16_t *idx, int n, char *out, size_t len)
{
    size_t o = 0;
    for (int i = 0; i < n; i++) {
        const char *w = bip39_get_word_by_index(NULL, idx[i]);
        if (!w) return -1;
        int r = snprintf(out + o, len - o, "%s%s", i ? " " : "", w);
        if (r < 0 || (size_t)r >= len - o) return -1;
        o += (size_t)r;
    }
    return 0;
}

// The typed seed words as list indices, `idx` wiped on any refusal. The
// count, or -1 when they are not 12 or 24 list words.
static int fp_parse(const char *mnemonic, uint16_t idx[24])
{
    char w[12];
    int n = 0;
    for (const char *p = mnemonic; *p;) {
        while (*p == ' ') p++;
        if (!*p) break;
        size_t l = 0;
        while (p[l] && p[l] != ' ') l++;
        int k = -1;
        if (n < 24 && l < sizeof w) {
            memcpy(w, p, l);
            w[l] = 0;
            k = word_index(w);
        }
        if (k < 0) { n = -1; break; }
        idx[n++] = (uint16_t)k;
        p += l;
    }
    wally_bzero(w, sizeof w);
    if (n != 12 && n != 24) { wally_bzero(idx, 24 * sizeof *idx); return -1; }
    return n;
}

#define NO_WORD 0xFFFFu   // small_word of a swap

// Small mistake m as a fix, and the seed words it touches as bits.
static uint32_t small_fix(const kiss_fpsearch_t *s, uint16_t m, kiss_fix_t *f)
{
    f->pos = s->small_pos[m];
    if (s->small_word[m] == NO_WORD) {
        f->kind = KISS_FIX_SWAP;
        f->word = 0;
        return 3u << f->pos;
    }
    f->kind = KISS_FIX_CHANGE;
    f->word = s->small_word[m];
    return 1u << f->pos;
}

// Whether (a, b) is a try of the small mistakes pass. Alone (a == b), only a
// spelled alike word that is no twin: the swaps and twins had their own pass.
// Together, two mistakes on different seed words, a swap that changes nothing
// never one of them.
static bool small_valid(const kiss_fpsearch_t *s, uint16_t a, uint16_t b)
{
    kiss_fix_t fa, fb;
    const uint32_t ma = small_fix(s, a, &fa);
    if (fa.kind == KISS_FIX_SWAP && s->idx[fa.pos] == s->idx[fa.pos + 1]) return false;
    if (a == b)
        return fa.kind == KISS_FIX_CHANGE
            && !kiss_lookalike(bip39_get_word_by_index(NULL, s->idx[fa.pos]),
                               bip39_get_word_by_index(NULL, fa.word));
    const uint32_t mb = small_fix(s, b, &fb);
    if (fb.kind == KISS_FIX_SWAP && s->idx[fb.pos] == s->idx[fb.pos + 1]) return false;
    return !(ma & mb);
}

// The small mistakes pass's next try at or after (ca, cb), the place moved
// past it. False when the pass has none left.
static bool small_next(kiss_fpsearch_t *s, uint16_t *a, uint16_t *b)
{
    while (s->ca < s->nsmall) {
        if (s->cb >= s->nsmall) { s->ca++; s->cb = s->ca; continue; }
        const uint16_t x = s->ca, y = s->cb++;
        if (small_valid(s, x, y)) { *a = x; *b = y; return true; }
    }
    return false;
}

int kiss_fpsearch_init(kiss_fpsearch_t *s, const char *mnemonic, const uint8_t fp[4])
{
    if (!s) return -1;
    kiss_fpsearch_wipe(s);              // a refused start leaves nothing either
    if (!mnemonic || !fp) return -1;
    const int n = fp_parse(mnemonic, s->idx);
    if (n < 0) { kiss_fpsearch_wipe(s); return -1; }
    s->n = (uint8_t)n;
    memcpy(s->fp, fp, 4);
    uint16_t m = 0;
    for (int p = 0; p + 1 < n; p++) {
        s->small_pos[m] = (uint8_t)p;
        s->small_word[m++] = NO_WORD;
    }
    // The pass's length, counted seed word by seed word rather than pair by
    // pair (small_valid over the whole triangle is too slow for the screen's
    // thread): each spelled alike word that is no twin alone, every two
    // changes on different seed words, each swap with every change off its
    // two seed words, and every two swaps that share no seed word.
    uint32_t chg[24] = {0}, all = 0, singles = 0;
    for (int p = 0; p < n; p++) {
        const char *t = bip39_get_word_by_index(NULL, s->idx[p]);
        for (int k = 0; k < BIP39_WORDLIST_LEN && chg[p] < KISS_CLOSE_MAX; k++) {
            const char *x = bip39_get_word_by_index(NULL, (size_t)k);
            if (k == s->idx[p] || !x) continue;
            const bool twin = kiss_lookalike(t, x);
            if (!twin && !kiss_spelled_alike(t, x)) continue;
            s->small_pos[m] = (uint8_t)p;
            s->small_word[m++] = (uint16_t)k;
            chg[p]++;
            singles += !twin;
        }
        all += chg[p];
    }
    s->nsmall = m;
    uint32_t pairs = 0, sq = 0;
    for (int p = 0; p < n; p++) sq += chg[p] * chg[p];
    pairs += (all * all - sq) / 2;
    for (int p = 0; p + 1 < n; p++) {
        if (s->idx[p] == s->idx[p + 1]) continue;
        pairs += all - chg[p] - chg[p + 1];
        for (int q = p + 2; q + 1 < n; q++) pairs += s->idx[q] != s->idx[q + 1];
    }
    s->small_n = singles + pairs;
    s->small_at = (uint32_t)(n - 1) + (uint32_t)n * BIP39_WORDLIST_LEN;
    s->total = s->small_at + s->small_n + (uint32_t)n * BIP39_WORDLIST_LEN;
    return 0;
}

static void fix_apply(uint16_t c[24], const uint16_t idx[24], const kiss_fix_t *f)
{
    if (f->kind == KISS_FIX_SWAP) { c[f->pos] = idx[f->pos + 1]; c[f->pos + 1] = idx[f->pos]; }
    else c[f->pos] = f->word;
}

// Try `t` of the search's order: 0 when it is not a candidate, 1 when it
// failed the checksum or the fingerprint, 2 when it gives the fingerprint,
// -1 when it could not be judged.
static int fpsearch_try(kiss_fpsearch_t *s, uint32_t t, int *derived)
{
    const int n = s->n;
    kiss_fix_t f = {0}, g = {0};
    int nf = 1;
    const uint32_t any_at = s->small_at + s->small_n;
    if (t < (uint32_t)(n - 1)) {
        f.kind = KISS_FIX_SWAP;
        f.pos = (uint8_t)t;
        if (s->idx[t] == s->idx[t + 1]) return 0;
    } else if (t >= s->small_at && t < any_at) {
        uint16_t a, b;
        // Each place in this pass is one try: running out early, or (below)
        // late, means the count at the start was wrong.
        if (!small_next(s, &a, &b)) return -1;
        small_fix(s, a, &f);
        if (b != a) { small_fix(s, b, &g); nf = 2; }
    } else {
        const bool twins = t < s->small_at;
        // The small pass must have run out exactly here: a count that came
        // out short would end it with tries never made.
        uint16_t a, b;
        if (t == any_at && small_next(s, &a, &b)) return -1;
        t -= twins ? (uint32_t)(n - 1) : any_at;
        f.kind = KISS_FIX_CHANGE;
        f.pos = (uint8_t)(t / BIP39_WORDLIST_LEN);
        f.word = (uint16_t)(t % BIP39_WORDLIST_LEN);
        if (f.word == s->idx[f.pos]) return 0;
        const bool twin = kiss_lookalike(bip39_get_word_by_index(NULL, s->idx[f.pos]),
                                         bip39_get_word_by_index(NULL, f.word));
        if (twin != twins) return 0;
    }
    uint16_t c[24];
    memcpy(c, s->idx, sizeof c);
    fix_apply(c, s->idx, &f);
    if (nf == 2) fix_apply(c, s->idx, &g);
    int r = 1;
    const int cs = idx_checksum(c, n);
    if (cs < 0) r = -1;
    else if (cs) {
        char m[WSEED_MAX_MNEMONIC];
        uint8_t got[4];
        (*derived)++;
        // A derivation that fails judged nothing: the search cannot go on to
        // say that no correction gives the fingerprint.
        if (idx_words(c, n, m, sizeof m) != 0 || kiss_seed_words_fp(m, got) != 0)
            r = -1;
        else if (!memcmp(got, s->fp, 4)) {
            s->fix = f;
            s->fix2 = g;
            s->nfix = (uint8_t)nf;
            r = 2;
        }
        wally_bzero(m, sizeof m);
        wally_bzero(got, sizeof got);
    }
    wally_bzero(c, sizeof c);
    return r;
}

int kiss_fpsearch_step(kiss_fpsearch_t *s, int budget)
{
    if (!s || !s->n) return 1;
    int derived = 0, looked = 0;
    while (!s->done && derived < budget && looked < 4096) {
        if (s->next >= s->total) { s->done = true; break; }
        const int r = fpsearch_try(s, s->next++, &derived);
        looked++;
        if (r == 2) { s->found = true; s->done = true; }
        if (r < 0) { s->failed = true; s->done = true; }
    }
    s->derived += (uint32_t)derived;
    return s->done ? 1 : 0;
}

int kiss_fpsearch_typed(const char *mnemonic, const uint8_t fp[4])
{
    uint16_t idx[24];
    if (!mnemonic || !fp) return -1;
    const int n = fp_parse(mnemonic, idx);
    if (n < 0) return -1;
    int r = idx_checksum(idx, n);
    if (r == 1) {                       // valid: its own fingerprint may be the one
        char m[WSEED_MAX_MNEMONIC];       // rebuilt, so spacing never matters
        uint8_t have[4];
        r = idx_words(idx, n, m, sizeof m) != 0 || kiss_seed_words_fp(m, have) != 0
            ? -1 : !memcmp(have, fp, 4);
        wally_bzero(m, sizeof m);
        wally_bzero(have, sizeof have);
    }
    wally_bzero(idx, sizeof idx);
    return r;
}

int kiss_fpsearch_words(const kiss_fpsearch_t *s, char *out, size_t n)
{
    if (!s || !out || !s->found) return -1;
    uint16_t c[24];
    memcpy(c, s->idx, sizeof c);
    fix_apply(c, s->idx, &s->fix);
    if (s->nfix == 2) fix_apply(c, s->idx, &s->fix2);
    int r = idx_words(c, s->n, out, n);
    wally_bzero(c, sizeof c);
    if (r) wally_bzero(out, n);
    return r;
}

void kiss_fpsearch_wipe(kiss_fpsearch_t *s)
{
    if (s) wally_bzero(s, sizeof *s);
}

int kiss_seed_words_fp(const char *mnemonic, uint8_t out[4])
{
    if (!mnemonic || !out || wally_init(0) != WALLY_OK)
        return 1;
    if (bip39_mnemonic_validate(NULL, mnemonic) != WALLY_OK)
        return 2;
    uint8_t seed[BIP39_SEED_LEN_512];
    size_t seed_len = 0;
    struct ext_key master = {0};
    uint8_t fp[BIP32_KEY_FINGERPRINT_LEN];
    int rc = 0;
    if (bip39_mnemonic_to_seed(mnemonic, NULL, seed, sizeof seed, &seed_len) != WALLY_OK
        || seed_len != sizeof seed)
        rc = 3;
    else if (bip32_key_from_seed(seed, sizeof seed, BIP32_VER_MAIN_PRIVATE, 0,
                                 &master) != WALLY_OK)
        rc = 4;
    else if (bip32_key_get_fingerprint(&master, fp, sizeof fp) != WALLY_OK)
        rc = 5;
    if (rc == 0)
        memcpy(out, fp, 4);
    wally_bzero(seed, sizeof seed);
    wally_bzero(&master, sizeof master);
    return rc;
}

// ---- backup verification: word-by-word compare (see kiss_seed.h) ----
static const char *skip_spaces(const char *p) { while (*p == ' ') p++; return p; }

int kiss_seed_diff_word(const char *typed, const char *stored)
{
    const char *a = skip_spaces(typed), *b = skip_spaces(stored);
    for (int idx = 0;; idx++) {
        // word boundaries in each string
        const char *ae = a; while (*ae && *ae != ' ') ae++;
        const char *be = b; while (*be && *be != ' ') be++;
        size_t al = (size_t)(ae - a), bl = (size_t)(be - b);
        if (al == 0 && bl == 0) return -1;            // both ended together: match
        if (al != bl || strncmp(a, b, al) != 0) return idx;   // word differs (or count differs)
        a = skip_spaces(ae);
        b = skip_spaces(be);
    }
}

int kiss_seed_suggest(const char *prefix, const char *out[], int n)
{
    // matches get their own stable rows — kiss_seed_word's ring would be
    // overwritten while we keep scanning past a match
    static char sug[8][12];
    if (!prefix || !out || n <= 0)
        return 0;
    if (n > 8) n = 8;
    size_t plen = strlen(prefix);
    int found = 0;
    for (int i = 0; i < BIP39_WORDLIST_LEN && found < n; i++) {
        const char *w = NULL;
        if (kiss_seed_word(i, &w) != 0)
            break;
        if (strncmp(w, prefix, plen) == 0) {
            snprintf(sug[found], sizeof sug[found], "%s", w);
            out[found] = sug[found];
            found++;
        }
    }
    return found;
}
