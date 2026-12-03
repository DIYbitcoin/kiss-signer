// Desktop tests for main/kiss_seed_sd.c: the sealed seed blob written to
// the SD card.
//
// The whole security claim of SD mode is "the card alone is useless", so
// these tests are mostly about rejection: a wrong device key, a flipped byte
// anywhere in the blob, a truncated file, a lying length field. Every one of
// them must fail closed with the output buffer zeroed, because the caller
// hands that buffer straight to the BIP39 layer.
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "kiss_crypto.h"
#include "kiss_duress.h"
#include "kiss_gword.h"
#include "platform_sd.h"

// Compile regression: FatFs and the filename digest must share a translation
// unit on device. Its 16-bit WORD must not collide with SHA-256's 32-bit word.
typedef uint16_t WORD;
#include "sha256/sha256.h"
_Static_assert(sizeof(WORD) == 2, "FatFs WORD stays 16-bit");
#include "kiss_simpath.h"
#include "kiss_usage.h"

void kiss_seed_test_set_flash_encrypted(int on);

// The fake card, wherever this run put it. These were literal "/tmp/simsd/..."
// strings, which is what SD_BASE happened to expand to -- so they agreed by
// coincidence, and stopped agreeing the moment a run could own its own scratch.
// See kiss_simpath.h.
static const char *sdp(char *buf, size_t n, const char *name)
{
    char base[192];
    snprintf(buf, n, "%s/%s", kiss_sim_path(base, sizeof base, "simsd"), name);
    return buf;
}

// Clear the card of transaction files between fixtures. This was a literal
// system("rm -f /tmp/simsd/*.psbt ...") seven times over, which quietly emptied
// a card nobody was using once the real one moved under KISS_SIM_TMP -- and the
// tests then measured the leftovers of whichever fixture ran before them.
static void clear_psbts(void)
{
    char base[192], cmd[512];
    snprintf(cmd, sizeof cmd, "rm -f '%s'/*.psbt '%s'/*.PSBT",
             kiss_sim_path(base, sizeof base, "simsd"),
             kiss_sim_path(base, sizeof base, "simsd"));
    if (system(cmd) != 0) { /* an empty card is not an error */ }
}

#include "kiss_seed.h"
#include "kiss_seed_sd.h"

#define SD_WORDS "abandon abandon abandon abandon abandon abandon " \
                 "abandon abandon abandon abandon abandon about"
#define SD_WORDS24 "legal winner thank year wave sausage worth useful legal " \
                   "winner thank yellow legal winner thank year wave sausage " \
                   "worth useful legal winner thank yellow"
#define SD_WORDS_ALT "legal winner thank year wave sausage worth useful legal " \
                     "winner thank yellow"

static int dfails;

static void dchk(const char *name, int ok) {
    if (ok) printf("PASS: %s\n", name);
    else { printf("FAIL: %s\n", name); dfails++; }
}

static int all_zero(const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) if (b[i]) return 0;
    return 1;
}

static int seed_loads_as(const char *want) {
    char got[WSEED_MAX_MNEMONIC];
    int ok = kiss_seed_load(got, sizeof got) == WSEED_OK &&
             strcmp(got, want) == 0;
    memset(got, 0, sizeof got);
    return ok;
}

// A card file, read as it is and opened with this device's key.
static int card_file_is(const char *name, const char *want) {
    uint8_t blob[SDSEED_MAX_BLOB], key[32];
    char got[WSEED_MAX_MNEMONIC];
    size_t n = 0;
    int ok = platform_sd_read_as_is(name, blob, sizeof blob, &n) == 0 &&
             sd_seed_device_key(key) == 0 &&
             sd_seed_open(key, blob, n, got, sizeof got) == 0 &&
             strcmp(got, want) == 0;
    memset(blob, 0, sizeof blob);
    memset(key, 0, sizeof key);
    memset(got, 0, sizeof got);
    return ok;
}

// Fixture file I/O that says when it failed, so a fixture that did not take
// cannot pass for the code under test.
static int file_get(const char *path, uint8_t *buf, size_t cap, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    *n = fread(buf, 1, cap, f);
    int ok = !ferror(f);
    return fclose(f) == 0 && ok;
}

static int file_put(const char *path, const uint8_t *buf, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = fwrite(buf, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}

// Another signer's seed file: a well formed one, sealed under that signer's
// own card key, which this signer does not have.
static const uint8_t FOREIGN_KEY[32] = {
    0x5a, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb,
    0xcc, 0xdd, 0xee, 0xf0, 0x01, 0x12, 0x23, 0x34, 0x45, 0x56, 0x67, 0x78,
    0x89, 0x9a, 0xab, 0xbc, 0xcd, 0xde, 0xef, 0xa5 };
static uint8_t s_foreign[SDSEED_MAX_BLOB];
static size_t s_foreign_len;
static int foreign_put(void) {
    return sd_seed_seal(FOREIGN_KEY, SD_WORDS_ALT, s_foreign, sizeof s_foreign,
                        &s_foreign_len) == 0 &&
           platform_sd_write_atomic(SDSEED_FILENAME, s_foreign,
                                    s_foreign_len) == 0;
}
// It is still on the card, byte for byte, and its own key still opens it.
static int foreign_stays(void) {
    uint8_t b[SDSEED_MAX_BLOB];
    char w[WSEED_MAX_MNEMONIC];
    size_t n = 0;
    int ok = platform_sd_read_as_is(SDSEED_FILENAME, b, sizeof b, &n) == 0 &&
             n == s_foreign_len && memcmp(b, s_foreign, n) == 0 &&
             sd_seed_open(FOREIGN_KEY, b, n, w, sizeof w) == 0 &&
             strcmp(w, SD_WORDS_ALT) == 0;
    memset(w, 0, sizeof w);
    return ok;
}

// The Sign screen's file list, at the layer that decides what it can show.
// The cap used to bite BEFORE the sort, so a full card showed an arbitrary
// FAT-order subset and the files that vanished left no trace -- on a real
// device test that read as "the card has two files" when it had nine. The
// contract now: the names kept are the FIRST `max` in display order (unsigned
// A-Z, then signed), and *total always says how many the card really holds.
static int test_sd_list(void) {
    clear_psbts();
    char names[4][SD_NAME_LEN];
    int total = 0;

    // seed 6 files, written in an order that is neither A-Z nor grouped, with
    // dot-junk that must never count. b- and d- are signed so the unsigned
    // three sort ahead of them despite the alphabet saying otherwise.
    static const char *fs[] = {
        "d-two-signed.psbt", "c-mid.psbt", "._c-mid.psbt",
        "a-first.psbt", "b-one-signed.psbt", "e-last.psbt",
    };
    for (size_t i = 0; i < sizeof fs / sizeof *fs; i++) {
        char p[256]; sdp(p, sizeof p, fs[i]);
        FILE *f = fopen(p, "wb");
        if (f) { fputs("x", f); fclose(f); }
    }

    int n = platform_sd_list_psbt(names, 4, &total);
    dchk("sd list: window filled", n == 4);
    dchk("sd list: total counts past the window", total == 5);
    dchk("sd list: unsigned lead in A-Z order",
         strcmp(names[0], "a-first.psbt") == 0 &&
         strcmp(names[1], "c-mid.psbt") == 0 &&
         strcmp(names[2], "e-last.psbt") == 0);
    dchk("sd list: first signed file takes the last slot",
         strcmp(names[3], "b-one-signed.psbt") == 0);

    // under the cap: everything shows and total agrees, so no hint fires
    { char p[256];
      remove(sdp(p, sizeof p, "d-two-signed.psbt"));
      remove(sdp(p, sizeof p, "e-last.psbt")); }
    n = platform_sd_list_psbt(names, 4, &total);
    dchk("sd list: under cap shows all", n == 3 && total == 3);

    clear_psbts();
    return 0;
}

// Which listed files already have a signature beside them on the card.
//
// The list screen used to answer this by asking whether the row's OWN name
// ended in -signed, so payment-01.psbt read UNSIGNED with payment-01-signed.psbt
// two rows below it, and the owner signed the same work twice. The tests that
// matter here are the ones that fail if anyone ever answers it from the array
// platform_sd_list_psbt returned instead of from the card.
static int test_sd_info(void) {
    platform_sd_info_t inf;
    dchk("info: present card answers", platform_sd_info(&inf) == 0);
    dchk("info: a card has a size", inf.total_bytes > 0);
    dchk("info: free never exceeds total", inf.free_bytes <= inf.total_bytes);
    dchk("info: the card has a name", inf.name[0] != 0);

    // The host accounting is a literal byte sum, so a write moves free by
    // exactly what it wrote and a delete gives it back.
    uint64_t before = inf.free_bytes;
    static const uint8_t kb[1000] = { 7 };
    dchk("info: write a 1000 byte file",
         platform_sd_write("info-probe.bin", kb, sizeof kb) == 0);
    dchk("info: re-read", platform_sd_info(&inf) == 0);
    dchk("info: free dropped by the file's bytes",
         before - inf.free_bytes == sizeof kb);
    dchk("info: delete it", platform_sd_delete("info-probe.bin") == 0);
    dchk("info: re-read again", platform_sd_info(&inf) == 0);
    dchk("info: free came back", inf.free_bytes == before);

    platform_sd_test_set_present(0);
    dchk("info: an empty slot refuses", platform_sd_info(&inf) < 0);
    platform_sd_test_set_present(1);
    return 0;
}

static int test_sd_signed_scan(void) {
    clear_psbts();
    static char names[24][SD_NAME_LEN];
    static uint8_t mark[24];
    char p[256];

    // THE WINDOW TRAP. 20 unsigned + 10 signed against a 24 name window: the
    // unsigned group sorts first and fills 20 slots, so only 4 signed names are
    // in names[] and the other 6 are invisible to it. Every one of the 20 must
    // still come back marked, because the scan reads the DIRECTORY.
    for (int i = 0; i < 20; i++) {
        { char nm[32]; snprintf(nm, sizeof nm, "f%02d.psbt", i); sdp(p, sizeof p, nm); }
        FILE *f = fopen(p, "wb"); if (f) { fputs("x", f); fclose(f); }
    }
    for (int i = 0; i < 10; i++) {              // siblings of f00..f09 only
        { char nm[32]; snprintf(nm, sizeof nm, "f%02d-signed.psbt", i); sdp(p, sizeof p, nm); }
        FILE *f = fopen(p, "wb"); if (f) { fputs("x", f); fclose(f); }
    }
    int total = 0;
    int n = platform_sd_list_psbt(names, 24, &total);
    dchk("scan: window is the trap (24 of 30)", n == 24 && total == 30);
    int nsig = platform_sd_signed_scan(names, mark, n, 0);
    dchk("scan: counts every signed file, not just the listed ones", nsig == 10);
    int marked = 0, wrong = 0;
    for (int i = 0; i < n; i++) {
        int want = (strncmp(names[i], "f0", 2) == 0 && !strstr(names[i], "-signed"));
        if (mark[i]) marked++;
        if (!!mark[i] != !!want) wrong++;
    }
    dchk("scan: all ten sources marked despite the window", marked == 10);
    dchk("scan: nothing else marked", wrong == 0);

    // case, and prefix. FAT preserves case but does not respect it; and
    // "payment-011.psbt" must not be claimed by "payment-01-signed.psbt".
    clear_psbts();
    const char *cs[] = { "payment-01.psbt", "payment-011.psbt",
                         "PAYMENT-01-SIGNED.PSBT" };
    for (size_t i = 0; i < sizeof cs / sizeof *cs; i++) {
        sdp(p, sizeof p, cs[i]);
        FILE *f = fopen(p, "wb"); if (f) { fputs("x", f); fclose(f); }
    }
    n = platform_sd_list_psbt(names, 24, &total);
    platform_sd_signed_scan(names, mark, n, 0);
    int m01 = -1, m011 = -1;
    for (int i = 0; i < n; i++) {
        if (strcmp(names[i], "payment-01.psbt") == 0)  m01 = mark[i];
        if (strcmp(names[i], "payment-011.psbt") == 0) m011 = mark[i];
    }
    dchk("scan: case insensitive sibling marks its source", m01 == 1);
    dchk("scan: a longer name is not claimed by the shorter one", m011 == 0);

    // a bare "-signed.psbt" owns no source and must mark nothing, not crash
    clear_psbts();
    char sp1[256], sp2[256];
    FILE *f = fopen(sdp(sp1, sizeof sp1, "-signed.psbt"), "wb");
    if (f) { fputs("x", f); fclose(f); }
    f = fopen(sdp(sp2, sizeof sp2, "lonely.psbt"), "wb");
    if (f) { fputs("x", f); fclose(f); }
    n = platform_sd_list_psbt(names, 24, &total);
    nsig = platform_sd_signed_scan(names, mark, n, 0);
    int any = 0;
    for (int i = 0; i < n; i++) if (mark[i]) any = 1;
    dchk("scan: a bare -signed.psbt counts but owns nothing",
         nsig == 1 && any == 0);

    // the sweep: every signed file goes, every unsigned file stays
    clear_psbts();
    const char *sw[] = { "keep-a.psbt", "keep-b.psbt",
                         "keep-a-signed.psbt", "gone-c-signed.psbt" };
    for (size_t i = 0; i < sizeof sw / sizeof *sw; i++) {
        sdp(p, sizeof p, sw[i]);
        FILE *g = fopen(p, "wb"); if (g) { fputs("x", g); fclose(g); }
    }
    dchk("scan: sweep removes exactly the signed files",
         platform_sd_signed_scan(NULL, NULL, 0, 1) == 2);
    n = platform_sd_list_psbt(names, 24, &total);
    dchk("scan: the unsigned files all survived", n == 2 && total == 2);
    dchk("scan: and they are the right two",
         strcmp(names[0], "keep-a.psbt") == 0 &&
         strcmp(names[1], "keep-b.psbt") == 0);
    dchk("scan: a swept card reports nothing left",
         platform_sd_signed_scan(names, mark, n, 0) == 0);

    clear_psbts();
    return 0;
}

// The words in internal flash carry the same tag as the card, under their own
// domain. Three things have to hold and none of them is the round trip: a
// wallet whose tag fails must not read as an empty device, a blob lifted off a
// card must not open as the flash copy, and a pre-tag plaintext device must
// come forward without losing the wallet or the state around it.
KISS_SIM_PATH_FN(keep_file_path, "kiss_seed.txt")
#define KEEP_FILE keep_file_path()

static size_t keep_bytes(uint8_t *buf, size_t cap) {
    FILE *f = fopen(KEEP_FILE, "rb");
    if (!f) return 0;
    size_t n = fread(buf, 1, cap, f);
    fclose(f);
    return n;
}

static int keep_put(const uint8_t *buf, size_t n) {
    FILE *f = fopen(KEEP_FILE, "wb");
    if (!f) return -1;
    int ok = fwrite(buf, 1, n, f) == n ? 0 : -1;
    if (fclose(f) != 0) ok = -1;
    return ok;
}

static void test_keep_tag(void) {
    uint8_t blob[SDSEED_MAX_BLOB], key[32];
    char got[WSEED_MAX_MNEMONIC];
    size_t n;

    dchk("keep: clean slate", kiss_seed_wipe() == WSEED_OK);
    dchk("keep: store words", kiss_seed_store(SD_WORDS) == WSEED_OK);
    dchk("keep: mode is KEEP", kiss_seed_mode() == WSEED_MODE_KEEP);
    dchk("keep: words round-trip", seed_loads_as(SD_WORDS));

    // ---- what is actually on the page ----
    n = keep_bytes(blob, sizeof blob);
    dchk("keep: stored form is a sealed blob",
         n > SDSEED_MAGIC_LEN &&
         memcmp(blob, SDSEED_MAGIC, SDSEED_MAGIC_LEN) == 0);
    dchk("keep: the mnemonic is not sitting in it in clear",
         n >= 12 && !memmem(blob, n, "abandon", 7));

    // ---- a flipped byte anywhere is caught, and reads as damage ----
    {
        int bad = 0, absent = 0;
        for (size_t i = 0; i < n; i++) {
            uint8_t save = blob[i];
            blob[i] ^= 0x01;
            if (keep_put(blob, n) != 0) { bad++; blob[i] = save; continue; }
            memset(got, 'x', sizeof got);
            int rc = kiss_seed_load(got, sizeof got);
            if (rc != WSEED_ERR_SD_CORRUPT) bad++;
            if (!all_zero(got, sizeof got)) bad++;
            // The one that matters: damage must never read as "no wallet",
            // or setup offers to make a new one on top of this seed.
            if (kiss_seed_exists() != 1) absent++;
            blob[i] = save;
        }
        (void)keep_put(blob, n);
        dchk("keep: every single-byte flip is refused", bad == 0);
        dchk("keep: damaged words still count as a wallet", absent == 0);
        dchk("keep: the intact blob still opens", seed_loads_as(SD_WORDS));
    }

    // ---- truncation ----
    {
        int bad = 0;
        for (size_t cut = 1; cut < n; cut++) {
            if (keep_put(blob, cut) != 0) { bad++; continue; }
            memset(got, 'x', sizeof got);
            if (kiss_seed_load(got, sizeof got) == WSEED_OK) bad++;
            if (!all_zero(got, sizeof got)) bad++;
        }
        (void)keep_put(blob, n);
        dchk("keep: every truncation is refused", bad == 0);
    }

    // ---- domain separation: a card blob is not a flash blob ----
    {
        uint8_t card[SDSEED_MAX_BLOB];
        size_t clen = 0;
        dchk("keep: seal the same words for the card",
             sd_seed_device_key(key) == 0 &&
             sd_seed_seal(key, SD_WORDS, card, sizeof card, &clen) == 0);
        dchk("keep: a card blob does not open as flash",
             keep_put(card, clen) == 0 &&
             kiss_seed_load(got, sizeof got) == WSEED_ERR_SD_CORRUPT);
        (void)keep_put(blob, n);

        // The domain alone, with the key held constant, so neither assertion
        // can be passing for the boring reason that the keys differ.
        uint8_t fkey[32], round[SDSEED_MAX_BLOB];
        size_t rlen = 0;
        dchk("keep: flash has its own key",
             sd_seed_domain_key(SDSEED_DOM_NVS, fkey) == 0 &&
             memcmp(fkey, key, 32) != 0);
        dchk("keep: one key, card domain, seals",
             sd_seed_seal_in(SDSEED_DOM_CARD, fkey, SD_WORDS, round,
                             sizeof round, &rlen) == 0);
        dchk("keep: and the flash domain will not open it",
             sd_seed_open_in(SDSEED_DOM_NVS, fkey, round, rlen,
                             got, sizeof got) != 0);
        dchk("keep: while its own domain does",
             sd_seed_open_in(SDSEED_DOM_CARD, fkey, round, rlen,
                             got, sizeof got) == 0 &&
             strcmp(got, SD_WORDS) == 0);
        memset(card, 0, sizeof card);
        memset(round, 0, sizeof round);
        memset(fkey, 0, sizeof fkey);
    }

    // ---- the pre-tag format comes forward ----
    {
        dchk("keep: plant a plaintext device",
             keep_put((const uint8_t *)SD_WORDS, strlen(SD_WORDS)) == 0);
        dchk("keep: a plaintext device still counts as a wallet",
             kiss_seed_exists() == 1);
        dchk("keep: plaintext words load", seed_loads_as(SD_WORDS));
        n = keep_bytes(blob, sizeof blob);
        dchk("keep: loading migrated it to a sealed blob",
             n > SDSEED_MAGIC_LEN &&
             memcmp(blob, SDSEED_MAGIC, SDSEED_MAGIC_LEN) == 0);
        dchk("keep: the migrated blob opens to the same words",
             seed_loads_as(SD_WORDS));
        dchk("keep: migration left the mode alone",
             kiss_seed_mode() == WSEED_MODE_KEEP);
        // A second load must not migrate again or disturb anything.
        dchk("keep: a migrated device is stable", seed_loads_as(SD_WORDS));
    }

    // ---- the two keys are destroyed at different moments ----
    //
    // Moving SD -> FLASH forgets the card key on purpose, to invalidate the
    // card left behind. If flash shared that key the destination would be
    // unreadable the instant it became authoritative, so this is the assertion
    // that keeps the two apart.
    {
        dchk("keep: forget the card key", sd_seed_forget_device_key() == 0);
        dchk("keep: flash words survive it", seed_loads_as(SD_WORDS));
    }

    // ---- a lost flash key is damage, not an empty device ----
    {
        dchk("keep: forget the flash key", sd_seed_forget_flash_key() == 0);
        memset(got, 'x', sizeof got);
        dchk("keep: sealed words without their key are refused",
             kiss_seed_load(got, sizeof got) == WSEED_ERR_SD_CORRUPT);
        dchk("keep: and leak nothing", all_zero(got, sizeof got));
        dchk("keep: and still count as a wallet", kiss_seed_exists() == 1);
    }

    memset(blob, 0, sizeof blob);
    memset(key, 0, sizeof key);
    dchk("keep: leave a clean device", kiss_seed_wipe() == WSEED_OK);
}

static void test_sd_export_names(void)
{
    clear_psbts();
    char sources[3][SD_NAME_LEN] = {
        "coordinator-payment-batch-xxxxxxxxxxxxxxxxxxxxxxxxx-a.psbt",
        "coordinator-payment-batch-xxxxxxxxxxxxxxxxxxxxxxxxx-b.psbt",
        "coordinator-payment-batch-xxxxxxxxxxxxxxxxxxxxxxxxx.psbt"
    };
    char outputs[3][SD_NAME_LEN] = {{0}};
    const uint8_t a[] = {1, 2, 3}, b[] = {4, 5, 6};
    uint8_t got[32], mark[3];
    size_t len = 0;
    for (int i = 0; i < 3; i++) {
        dchk("exports: plant same-prefix sources",
             platform_sd_write(sources[i], a, sizeof a) == 0);
        dchk("exports: save distinct same-prefix transactions",
             platform_sd_write_signed(sources[i], i == 1 ? b : a, sizeof a,
                                       outputs[i], sizeof outputs[i]) >= 0);
    }
    dchk("exports: long and boundary-length names stay distinct",
         strcmp(outputs[0], outputs[1]) && strcmp(outputs[0], outputs[2]) &&
         strcmp(outputs[1], outputs[2]));
    dchk("exports: first export survives later saves",
         platform_sd_read(outputs[0], got, sizeof got, &len) == 0 &&
         len == sizeof a && memcmp(got, a, len) == 0);
    dchk("exports: second export has its own bytes",
         platform_sd_read(outputs[1], got, sizeof got, &len) == 0 &&
         len == sizeof b && memcmp(got, b, len) == 0);
    dchk("exports: scan recognizes all three source names",
         platform_sd_signed_scan(sources, mark, 3, 0) == 3 &&
         mark[0] && mark[1] && mark[2]);
    char retry[SD_NAME_LEN];
    dchk("exports: identical retry keeps the same filename",
         platform_sd_write_signed(sources[0], a, sizeof a, retry, sizeof retry) >= 0 &&
         strcmp(retry, outputs[0]) == 0);
    dchk("exports: already-signed import does not append another suffix",
         platform_sd_write_signed(outputs[0], a, sizeof a, retry, sizeof retry) >= 0 &&
         strcmp(retry, outputs[0]) == 0);
    dchk("exports: different bytes cannot overwrite an export",
         platform_sd_write_signed(sources[0], b, sizeof b, retry, sizeof retry) < 0);
    dchk("exports: refused replacement preserves original bytes",
         platform_sd_read(outputs[0], got, sizeof got, &len) == 0 &&
         len == sizeof a && memcmp(got, a, len) == 0);
    dchk("exports: original source is untouched",
         platform_sd_read(sources[1], got, sizeof got, &len) == 0 &&
         len == sizeof a && memcmp(got, a, len) == 0);
    char upper[SD_NAME_LEN];
    for (size_t i = 0; i <= strlen(sources[0]); i++)
        upper[i] = sources[0][i] >= 'a' && sources[0][i] <= 'z' ?
                   sources[0][i] - ('a' - 'A') : sources[0][i];
    dchk("exports: case aliases cannot overwrite a different export",
         platform_sd_write_signed(upper, b, sizeof b, retry, sizeof retry) < 0);
    dchk("exports: identical case alias reuses actual filename",
         platform_sd_write_signed(upper, a, sizeof a, retry, sizeof retry) >= 0 &&
         strcmp(retry, outputs[0]) == 0);
    dchk("exports: retries create no extra files",
         platform_sd_signed_scan(NULL, NULL, 0, 0) == 3);

    char longest[SD_NAME_LEN];
    memset(longest, 'z', sizeof longest);
    memcpy(longest + SD_NAME_LEN - 6, ".psbt", 6);
    dchk("exports: maximum accepted source length exports within limit",
         platform_sd_write_signed(longest, a, sizeof a, retry, sizeof retry) >= 0 &&
         strlen(retry) < SD_NAME_LEN);
    dchk("exports: output buffer may alias source",
         platform_sd_signed_name(retry, retry, sizeof retry) == 0);
    dchk("exports: small output buffers refuse without writing",
         platform_sd_write_signed("small.psbt", a, sizeof a, retry, 4) < 0 &&
         platform_sd_read("small-signed.psbt", got, sizeof got, &len) < 0);
    dchk("exports: invalid input name refuses",
         platform_sd_signed_name("../bad.psbt", retry, sizeof retry) < 0);

    // An interrupted replacement can leave only a backup. Recover it before
    // deciding that the destination is unused, or a collision loses that file.
    char target[256], backup[256], side[SD_NAME_LEN + 8];
    snprintf(side, sizeof side, "%s.bak", outputs[0]);
    dchk("exports: stage interrupted replacement",
         rename(sdp(target, sizeof target, outputs[0]),
                sdp(backup, sizeof backup, side)) == 0);
    dchk("exports: recovered backup cannot be overwritten by different bytes",
         platform_sd_write_signed(sources[0], b, sizeof b, retry, sizeof retry) < 0);
    dchk("exports: recovered export retains its bytes",
         platform_sd_read(outputs[0], got, sizeof got, &len) == 0 &&
         len == sizeof a && memcmp(got, a, len) == 0);
    clear_psbts();
}

int test_sdseed_layer(void) {
    test_sd_list();
    test_sd_info();
    test_sd_signed_scan();
    test_sd_export_names();
    uint8_t key[32], key2[32];
    uint8_t blob[SDSEED_MAX_BLOB], blob2[SDSEED_MAX_BLOB];
    size_t len = 0, len2 = 0;
    char got[WSEED_MAX_MNEMONIC];

    // ---- the device key ----
    dchk("device key reads", sd_seed_device_key(key) == 0);
    dchk("device key is not all zero", !all_zero(key, sizeof key));
    dchk("device key is stable across calls",
         sd_seed_device_key(key2) == 0 && memcmp(key, key2, 32) == 0);

    // ---- roundtrip ----
    dchk("seal 12 words", sd_seed_seal(key, SD_WORDS, blob, sizeof blob, &len) == 0);
    dchk("blob carries the magic", memcmp(blob, SDSEED_MAGIC, SDSEED_MAGIC_LEN) == 0);
    dchk("blob is header + ciphertext + tag",
         len > SDSEED_HDR_LEN + SDSEED_TAG_LEN && len <= SDSEED_MAX_BLOB);
    dchk("the mnemonic is not sitting in the blob in clear",
         memmem(blob, len, "abandon", 7) == NULL);
    dchk("open 12 words", sd_seed_open(key, blob, len, got, sizeof got) == 0);
    dchk("12 words round-trip exactly", strcmp(got, SD_WORDS) == 0);

    dchk("seal 24 words", sd_seed_seal(key, SD_WORDS24, blob2, sizeof blob2, &len2) == 0);
    dchk("open 24 words", sd_seed_open(key, blob2, len2, got, sizeof got) == 0);
    dchk("24 words round-trip exactly", strcmp(got, SD_WORDS24) == 0);

    // A fresh iv every write, so two seals of the same words are not the same
    // bytes on the card. Otherwise anyone holding two cards learns whether
    // they carry the same wallet without decrypting either.
    {
        uint8_t again[SDSEED_MAX_BLOB];
        size_t again_len = 0;
        dchk("seal the same words twice",
             sd_seed_seal(key, SD_WORDS, again, sizeof again, &again_len) == 0);
        dchk("two seals of one mnemonic differ (fresh iv)",
             again_len == len && memcmp(again, blob, len) != 0);
    }

    // ---- a wrong device key ----
    {
        uint8_t wrong[32];
        memcpy(wrong, key, 32);
        wrong[31] ^= 0x01;                 // one bit
        memset(got, 'x', sizeof got);
        dchk("wrong device key is refused",
             sd_seed_open(wrong, blob, len, got, sizeof got) != 0);
        dchk("wrong device key leaks nothing", all_zero(got, sizeof got));
    }

    // ---- every single-byte corruption ----
    {
        int bad = 0, leaked = 0;
        for (size_t i = 0; i < len; i++) {
            uint8_t save = blob[i];
            blob[i] ^= 0x40;
            memset(got, 'x', sizeof got);
            if (sd_seed_open(key, blob, len, got, sizeof got) == 0) bad++;
            else if (!all_zero(got, sizeof got)) leaked++;
            blob[i] = save;
        }
        dchk("every single-byte flip is rejected", bad == 0);
        dchk("no rejected blob leaves plaintext behind", leaked == 0);
    }

    // ---- truncation at every offset ----
    {
        int bad = 0;
        for (size_t n = 0; n < len; n++) {
            memset(got, 'x', sizeof got);
            if (sd_seed_open(key, blob, n, got, sizeof got) == 0) bad++;
        }
        dchk("every truncation is rejected", bad == 0);
    }

    // ---- a lying length field ----
    {
        uint8_t l[SDSEED_MAX_BLOB];
        memcpy(l, blob, len);
        l[24] = 0xff; l[25] = 0xff; l[26] = 0xff; l[27] = 0xff;
        memset(got, 'x', sizeof got);
        dchk("a huge declared length is refused",
             sd_seed_open(key, l, len, got, sizeof got) != 0);
        memcpy(l, blob, len);
        l[24] = l[25] = l[26] = l[27] = 0;      // zero-length ciphertext
        memset(got, 'x', sizeof got);
        dchk("a zero declared length is refused",
             sd_seed_open(key, l, len, got, sizeof got) != 0);
        memcpy(l, blob, len);
        l[24] = 7;                              // not a whole AES block
        memset(got, 'x', sizeof got);
        dchk("a non-block-multiple length is refused",
             sd_seed_open(key, l, len, got, sizeof got) != 0);
    }

    // A big, internally consistent file on the card. The header agrees with
    // its own size, so only the ciphertext bound stops this: nothing about a
    // 4KB "mnemonic" should ever reach the cipher.
    {
        static uint8_t big[4096];
        memcpy(big, blob, SDSEED_HDR_LEN);
        size_t ct = sizeof big - SDSEED_HDR_LEN - SDSEED_TAG_LEN;
        ct -= ct % 16;
        big[24] = (uint8_t)ct; big[25] = (uint8_t)(ct >> 8);
        big[26] = (uint8_t)(ct >> 16); big[27] = (uint8_t)(ct >> 24);
        memset(got, 'x', sizeof got);
        dchk("an oversized ciphertext is refused",
             sd_seed_open(key, big, SDSEED_HDR_LEN + ct + SDSEED_TAG_LEN,
                          got, sizeof got) != 0);
        dchk("an oversized blob leaks nothing", all_zero(got, sizeof got));
    }

    // ---- a foreign magic ----
    {
        uint8_t m[SDSEED_MAX_BLOB];
        memcpy(m, blob, len);
        m[7] = '2';                             // KISSSD02, a format we do not know
        memset(got, 'x', sizeof got);
        dchk("an unknown format version is refused",
             sd_seed_open(key, m, len, got, sizeof got) != 0);
    }

    // ---- caller buffer too small ----
    {
        char tiny[8];
        memset(tiny, 'x', sizeof tiny);
        dchk("a too-small output buffer is refused",
             sd_seed_open(key, blob, len, tiny, sizeof tiny) != 0);
        dchk("a refused open still zeroes the small buffer",
             all_zero(tiny, sizeof tiny));
    }

    // ---- seal refuses what it cannot fit ----
    {
        uint8_t small[32];
        size_t n = 12345;
        dchk("seal refuses a buffer it would overrun",
             sd_seed_seal(key, SD_WORDS, small, sizeof small, &n) != 0);
        dchk("a refused seal reports no length", n == 0);
    }

    // ---- integrated storage modes ---------------------------------------
    // All six directed transitions. The host SD seam is fault-injectable so
    // destination-first behavior is tested rather than inferred from comments.
    platform_sd_test_set_present(1);
    platform_sd_test_fail_next(0);
    kiss_seed_test_fail_next(0);
    dchk("storage: clean slate", kiss_seed_wipe() == WSEED_OK);
    dchk("storage: start in KEEP", kiss_seed_store(SD_WORDS) == WSEED_OK);

    uint8_t move_key[32], same_key[32];
    dchk("storage: pre-create device key", sd_seed_device_key(move_key) == 0);

    // Failure before destination commit: source/mode stay KEEP.
    platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_WRITE);
    dchk("storage: injected SD write fails",
         kiss_seed_move_to(WSEED_MODE_SD) == WSEED_ERR_SD_IO);
    dchk("storage: failed write leaves KEEP", kiss_seed_mode() == WSEED_MODE_KEEP);
    dchk("storage: failed write preserves words", seed_loads_as(SD_WORDS));

    platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_RENAME);
    dchk("storage: injected atomic rename fails",
         kiss_seed_move_to(WSEED_MODE_SD) == WSEED_ERR_SD_IO);
    dchk("storage: failed rename leaves KEEP", kiss_seed_mode() == WSEED_MODE_KEEP);
    dchk("storage: failed rename preserves words", seed_loads_as(SD_WORDS));

    platform_sd_test_set_present(0);
    dchk("storage: absent card is distinct",
         kiss_seed_move_to(WSEED_MODE_SD) == WSEED_ERR_SD_MISSING);
    dchk("storage: absent card leaves KEEP words", seed_loads_as(SD_WORDS));
    platform_sd_test_set_present(1);

    // A metadata failure before publish rolls the verified card back. If mode
    // SD did publish but old-flash cleanup failed, CLEANUP means card is active.
    kiss_seed_test_fail_next(WSEED_TEST_FAIL_MODE_WRITE);
    dchk("storage: SD publish-mode failure is reported",
         kiss_seed_move_to(WSEED_MODE_SD) == WSEED_ERR_SD_IO);
    dchk("storage: publish-mode failure leaves KEEP source",
         kiss_seed_mode() == WSEED_MODE_KEEP && seed_loads_as(SD_WORDS));
    dchk("storage: uncommitted card rolled back",
         platform_sd_read(SDSEED_FILENAME, blob2, sizeof blob2, &len2) != 0);

    kiss_seed_test_fail_next(WSEED_TEST_FAIL_SEED_REMOVE);
    dchk("storage: post-publish cleanup failure is explicit",
         kiss_seed_move_to(WSEED_MODE_SD) == WSEED_ERR_CLEANUP);
    dchk("storage: cleanup failure keeps authoritative SD",
         kiss_seed_mode() == WSEED_MODE_SD && seed_loads_as(SD_WORDS));
    dchk("storage: cleanup state can move safely back to KEEP",
         kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK);

    // Setup commit uses the same publish contract. CLEANUP after mode SD is
    // active must retain the card, and replacing SD -> SD needs no mode publish.
    kiss_seed_stage_mode(WSEED_MODE_SD);
    dchk("storage: stage SD setup replacement",
         kiss_seed_stage(SD_WORDS_ALT) == WSEED_OK);
    kiss_seed_test_fail_next(WSEED_TEST_FAIL_SEED_REMOVE);
    dchk("storage: SD setup post-publish cleanup is explicit",
         kiss_seed_commit() == WSEED_ERR_CLEANUP);
    dchk("storage: cleanup setup committed SD words",
         kiss_seed_mode() == WSEED_MODE_SD && seed_loads_as(SD_WORDS_ALT));
    kiss_seed_stage_mode(WSEED_MODE_SD);
    dchk("storage: stage SD -> SD replacement",
         kiss_seed_stage(SD_WORDS) == WSEED_OK);
    dchk("storage: SD -> SD replacement commits",
         kiss_seed_commit() == WSEED_OK);
    dchk("storage: SD -> SD replacement words", seed_loads_as(SD_WORDS));

    // SD -> SD where the new file lands and its readback then fails. The card
    // may already hold the new wallet, so this is not "nothing was saved": the
    // staging and the previous file both stay until a read proves the new one,
    // and the way in of the replaced wallet goes now, as on any commit.
    {
        char bak[256], cur[256], modef[256], base[192];
        sdp(bak, sizeof bak, SDSEED_FILENAME ".bak");
        sdp(cur, sizeof cur, SDSEED_FILENAME);
        snprintf(modef, sizeof modef, "%s",
                 kiss_sim_path(base, sizeof base, "kiss_seed_mode.txt"));
        uint8_t keep[SDSEED_MAX_BLOB];
        size_t kn = 0;
        gw_template_t t;
        memset(&t, 0, sizeof t);
        t.strokes = 2;
        t.set = 1;
        dchk("storage: unverified: a word before the replacement",
             gw_stored_set(&t) == 0 && gw_stored_any());
        kiss_seed_stage_mode(WSEED_MODE_SD);
        dchk("storage: unverified: stage SD -> SD",
             kiss_seed_stage(SD_WORDS_ALT) == WSEED_OK);
        platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_READ);
        dchk("storage: unverified: a failed readback has its own result",
             kiss_seed_commit() == WSEED_ERR_UNVERIFIED);
        dchk("storage: unverified: the previous file holds the old words",
             card_file_is(SDSEED_FILENAME ".bak", SD_WORDS));
        dchk("storage: unverified: the new file holds the new words",
             card_file_is(SDSEED_FILENAME, SD_WORDS_ALT));
        dchk("storage: unverified: the replaced wallet's word is gone",
             !gw_stored_any());
        // With the card out, only the staging can answer a load.
        platform_sd_test_set_present(0);
        dchk("storage: unverified: the staged words are still held",
             seed_loads_as(SD_WORDS_ALT));
        dchk("storage: unverified: no card at retry stays unverified",
             kiss_seed_commit() == WSEED_ERR_UNVERIFIED &&
             seed_loads_as(SD_WORDS_ALT));
        platform_sd_test_set_present(1);
        dchk("storage: unverified: save the new file for the cases below",
             file_get(cur, keep, sizeof keep, &kn) && kn > 0);
        // A retry that reads garbage: still unverified, and the previous
        // file survives it. A read that ran the usual recovery first would
        // have removed it, since the new file is present.
        dchk("storage: unverified: garble the new file",
             file_put(cur, (const uint8_t *)"not a sealed seed", 17));
        dchk("storage: unverified: a garbled retry stays unverified",
             kiss_seed_commit() == WSEED_ERR_UNVERIFIED);
        dchk("storage: unverified: a garbled retry keeps the previous file",
             card_file_is(SDSEED_FILENAME ".bak", SD_WORDS));
        // A file this device sealed, holding other words: it opens, so only
        // the comparison with the staged words can refuse it.
        {
            uint8_t other[SDSEED_MAX_BLOB], key[32];
            size_t on = 0;
            dchk("storage: unverified: seal other words on this device",
                 sd_seed_device_key(key) == 0 &&
                 sd_seed_seal(key, SD_WORDS24, other, sizeof other, &on) == 0 &&
                 file_put(cur, other, on));
            memset(key, 0, sizeof key);
            dchk("storage: unverified: other words on the card stay unverified",
                 kiss_seed_commit() == WSEED_ERR_UNVERIFIED &&
                 card_file_is(SDSEED_FILENAME ".bak", SD_WORDS));
        }
        dchk("storage: unverified: put the new file back",
             file_put(cur, keep, kn));
        // The mode file gone (it reads as KEEP) and a word written since the
        // forget: the retry still only reads the card, writes nothing, and
        // does not forget again.
        dchk("storage: unverified: a word written after the forget",
             gw_stored_set(&t) == 0);
        dchk("storage: unverified: the mode file goes",
             remove(modef) == 0);
        int writes = platform_sd_test_writes();
        dchk("storage: unverified: retry verifies",
             kiss_seed_commit() == WSEED_OK);
        dchk("storage: unverified: the retry wrote nothing",
             platform_sd_test_writes() == writes);
        dchk("storage: unverified: the retry did not forget again",
             gw_stored_any());
        dchk("storage: unverified: the previous file goes once verified",
             access(bak, F_OK) != 0);
        dchk("storage: unverified: nothing is left staged",
             kiss_seed_commit() == WSEED_ERR_NO_SEED);
        dchk("storage: unverified: the mode file back",
             file_put(modef, (const uint8_t *)"2", 1) &&
             kiss_seed_mode() == WSEED_MODE_SD);
        (void)kiss_duress_forget();

        // A power cut while unverified: RAM forgets everything, and the next
        // ordinary read of a card file that will not open must leave the
        // previous file where it is. Once the card file opens, it goes.
        kiss_seed_stage_mode(WSEED_MODE_SD);
        dchk("storage: unverified: stage the fixture words again",
             kiss_seed_stage(SD_WORDS) == WSEED_OK);
        platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_READ);
        dchk("storage: unverified: second unverified commit",
             kiss_seed_commit() == WSEED_ERR_UNVERIFIED &&
             file_get(cur, keep, sizeof keep, &kn) && kn > 0);
        kiss_seed_test_reboot();
        dchk("storage: unverified: garble after the power cut",
             file_put(cur, (const uint8_t *)"not a sealed seed", 17));
        dchk("storage: unverified: an unreadable card file does not load",
             !seed_loads_as(SD_WORDS) && !seed_loads_as(SD_WORDS_ALT));
        dchk("storage: unverified: that read keeps the previous file",
             card_file_is(SDSEED_FILENAME ".bak", SD_WORDS_ALT));
        dchk("storage: unverified: put the card file back",
             file_put(cur, keep, kn));
        dchk("storage: unverified: the card file loads after the power cut",
             seed_loads_as(SD_WORDS));
        dchk("storage: unverified: and the previous file goes then",
             access(bak, F_OK) != 0);
        (void)kiss_duress_forget();
    }
    // A promotion that failed with the previous file aside and the new one
    // still beside it: the next recovery promotes the new file, so it counts
    // as written, and the retry's read finishes it.
    {
        char tmp[256], bak[256];
        sdp(tmp, sizeof tmp, SDSEED_FILENAME ".tmp");
        sdp(bak, sizeof bak, SDSEED_FILENAME ".bak");
        kiss_seed_stage_mode(WSEED_MODE_SD);
        dchk("storage: half promoted: stage other words SD -> SD",
             kiss_seed_stage(SD_WORDS_ALT) == WSEED_OK);
        platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_PROMOTE);
        dchk("storage: half promoted: counts as written",
             kiss_seed_commit() == WSEED_ERR_UNVERIFIED && kiss_seed_must_keep());
        dchk("storage: half promoted: both files are left beside the target",
             access(tmp, F_OK) == 0 && access(bak, F_OK) == 0);
        platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_PROBE);
        dchk("storage: half promoted: a probe that errs stops the recovery",
             platform_sd_read(SDSEED_FILENAME, blob2, sizeof blob2, &len2) == -3 &&
             access(tmp, F_OK) == 0 && access(bak, F_OK) == 0);
        platform_sd_test_fail_next(0);
        dchk("storage: half promoted: a recovering read promotes the new file",
             platform_sd_read(SDSEED_FILENAME, blob2, sizeof blob2, &len2) == 0 &&
             access(tmp, F_OK) != 0);
        dchk("storage: half promoted: and keeps the previous one until it opens",
             access(bak, F_OK) == 0);
        dchk("storage: half promoted: the retry finishes it",
             kiss_seed_commit() == WSEED_OK && seed_loads_as(SD_WORDS_ALT) &&
             card_file_is(SDSEED_FILENAME, SD_WORDS_ALT));
        dchk("storage: half promoted: and the previous file goes",
             access(tmp, F_OK) != 0 && access(bak, F_OK) != 0);
        // Again, with the retry's own read doing the promotion.
        kiss_seed_stage_mode(WSEED_MODE_SD);
        dchk("storage: half promoted: stage the fixture words",
             kiss_seed_stage(SD_WORDS) == WSEED_OK);
        platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_PROMOTE);
        dchk("storage: half promoted: written again",
             kiss_seed_commit() == WSEED_ERR_UNVERIFIED &&
             access(tmp, F_OK) == 0 && access(bak, F_OK) == 0);
        dchk("storage: half promoted: a direct retry finishes it",
             kiss_seed_commit() == WSEED_OK && seed_loads_as(SD_WORDS) &&
             card_file_is(SDSEED_FILENAME, SD_WORDS) &&
             access(tmp, F_OK) != 0 && access(bak, F_OK) != 0);
    }

    dchk("storage: return replacement fixture to KEEP",
         kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK);

    // KEEP -> SD whose readback fails: the mode was never published, so the
    // KEEP wallet still owns the device. The card file comes off the card,
    // which is what makes "nothing was saved" true. Setup and Settings both.
    {
        char cur[256], bak[256];
        sdp(cur, sizeof cur, SDSEED_FILENAME);
        sdp(bak, sizeof bak, SDSEED_FILENAME ".bak");
        // A file left on the card from before: from KEEP it is not a wallet,
        // so nothing of it is kept beside the candidate.
        dchk("storage: candidate: a stale card file",
             file_put(cur, (const uint8_t *)"stale", 5));
        kiss_seed_stage_mode(WSEED_MODE_SD);
        dchk("storage: candidate: stage KEEP -> SD",
             kiss_seed_stage(SD_WORDS_ALT) == WSEED_OK);
        platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_READ);
        int crc = kiss_seed_commit();
        dchk("storage: candidate: a failed readback is an ordinary failure",
             crc != WSEED_OK && crc != WSEED_ERR_RECOVER &&
             crc != WSEED_ERR_UNVERIFIED && !kiss_seed_must_keep());
        dchk("storage: candidate: the card file is taken off",
             access(cur, F_OK) != 0);
        dchk("storage: candidate: and nothing is kept beside it",
             access(bak, F_OK) != 0);
        kiss_seed_discard();
        dchk("storage: candidate: the KEEP wallet is untouched",
             kiss_seed_mode() == WSEED_MODE_KEEP && seed_loads_as(SD_WORDS));
        // The same, with the card refusing the delete as well: the stale
        // file must not be left behind as the copy a later read brings back.
        dchk("storage: candidate: a stale card file again",
             file_put(cur, (const uint8_t *)"stale", 5));
        kiss_seed_stage_mode(WSEED_MODE_SD);
        dchk("storage: candidate: stage KEEP -> SD again",
             kiss_seed_stage(SD_WORDS_ALT) == WSEED_OK);
        platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_READ |
                                   PLATFORM_SD_TEST_FAIL_DELETE);
        dchk("storage: candidate: an undeletable candidate is a rollback",
             kiss_seed_commit() == WSEED_ERR_ROLLBACK);
        dchk("storage: candidate: with no stale file kept beside it",
             access(bak, F_OK) != 0);
        kiss_seed_discard();
        unlink(cur);
        platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_READ);
        dchk("storage: candidate: a move to SD that fails its readback",
             kiss_seed_move_to(WSEED_MODE_SD) != WSEED_OK);
        dchk("storage: candidate: leaves no card file either",
             access(cur, F_OK) != 0 && kiss_seed_mode() == WSEED_MODE_KEEP &&
             seed_loads_as(SD_WORDS));
    }

    // KEEP -> SD where the mode write and the drop of the internal copy went
    // through, and only the read that confirms the mode failed. The card may
    // be the only copy now, so it is never rolled back.
    {
        char cur[256];
        sdp(cur, sizeof cur, SDSEED_FILENAME);
        gw_template_t t;
        memset(&t, 0, sizeof t);
        t.strokes = 2;
        t.set = 1;
        dchk("storage: unsure publish: a word before",
             gw_stored_set(&t) == 0);
        kiss_seed_stage_mode(WSEED_MODE_SD);
        dchk("storage: unsure publish: stage KEEP -> SD",
             kiss_seed_stage(SD_WORDS_ALT) == WSEED_OK);
        kiss_seed_test_fail_next(WSEED_TEST_FAIL_PUBLISH_READ);
        dchk("storage: unsure publish: setup keeps the words",
             kiss_seed_commit() == WSEED_ERR_RECOVER && kiss_seed_must_keep());
        dchk("storage: unsure publish: the card file stays",
             card_file_is(SDSEED_FILENAME, SD_WORDS_ALT));
        dchk("storage: unsure publish: the replaced word goes",
             !gw_stored_any());
        // Any failure of a later try keeps the words too, whatever it is.
        platform_sd_test_set_present(0);
        dchk("storage: unsure publish: a retry with no card keeps the words",
             kiss_seed_commit() == WSEED_ERR_RECOVER && kiss_seed_must_keep());
        platform_sd_test_set_present(1);
        dchk("storage: unsure publish: the retry commits",
             kiss_seed_commit() == WSEED_OK &&
             kiss_seed_mode() == WSEED_MODE_SD && seed_loads_as(SD_WORDS_ALT));
        dchk("storage: unsure publish: back to KEEP",
             kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK);
        kiss_seed_test_fail_next(WSEED_TEST_FAIL_PUBLISH_READ);
        dchk("storage: unsure publish: a move keeps the card",
             kiss_seed_move_to(WSEED_MODE_SD) == WSEED_ERR_RECOVER &&
             card_file_is(SDSEED_FILENAME, SD_WORDS_ALT) &&
             seed_loads_as(SD_WORDS_ALT));
        dchk("storage: unsure publish: back to KEEP with the fixture words",
             kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK &&
             kiss_seed_store(SD_WORDS) == WSEED_OK && seed_loads_as(SD_WORDS));
        (void)kiss_duress_forget();
    }

    // KEEP -> SD: encrypted destination verifies before one metadata publish.
    dchk("storage: capture key before KEEP -> SD",
         sd_seed_device_key(move_key) == 0);
    // The flash key, captured the same way and for the opposite reason: dkey
    // has to survive the move because it reads the card, and nkey has to NOT,
    // because it is the only thing that opens the copy left in flash.
    uint8_t nkey_before[32], nkey_after[32];
    dchk("storage: capture flash key before KEEP -> SD",
         sd_seed_domain_key(SDSEED_DOM_NVS, nkey_before) == 0);
    dchk("storage: KEEP -> SD", kiss_seed_move_to(WSEED_MODE_SD) == WSEED_OK);
    dchk("storage: mode reads SD", kiss_seed_mode() == WSEED_MODE_SD);
    dchk("storage: SD words round-trip", seed_loads_as(SD_WORDS));
    dchk("storage: dkey survives KEEP -> SD",
         sd_seed_device_key(same_key) == 0 &&
         memcmp(move_key, same_key, sizeof move_key) == 0);
    // The move used to erase only the pre-tag "words" key, so the sealed blob
    // and the nkey that opens it both stayed on the device while the screen
    // said the internal copy was gone -- the card was not a second factor at
    // all. sd_seed_domain_key mints a fresh key when there is none, so a key
    // that comes back DIFFERENT is the proof the old one was destroyed.
    dchk("storage: KEEP -> SD destroys the flash key",
         sd_seed_domain_key(SDSEED_DOM_NVS, nkey_after) == 0 &&
         memcmp(nkey_before, nkey_after, sizeof nkey_before) != 0);
    // And the card is still the wallet afterwards: a scrub that took the
    // destination with it would pass the line above and lose the coins.
    dchk("storage: SD still authoritative after the scrub",
         kiss_seed_mode() == WSEED_MODE_SD && seed_loads_as(SD_WORDS));

    // Missing/corrupt second factor is not factory-fresh and never falls back
    // to stale NVS words.
    platform_sd_test_set_present(0);
    memset(got, 'x', sizeof got);
    dchk("storage: configured SD still exists without card",
         kiss_seed_exists() == 1);
    dchk("storage: SD load reports missing card",
         kiss_seed_load(got, sizeof got) == WSEED_ERR_SD_MISSING);
    dchk("storage: missing-card load clears output", all_zero(got, sizeof got));
    dchk("storage: missing card cannot move to KEEP",
         kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_ERR_SD_MISSING);
    dchk("storage: missing card leaves mode SD", kiss_seed_mode() == WSEED_MODE_SD);
    platform_sd_test_set_present(1);

    platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_READ);
    dchk("storage: injected SD read is distinct",
         kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_ERR_SD_IO);
    dchk("storage: failed read leaves SD", kiss_seed_mode() == WSEED_MODE_SD);

    kiss_seed_test_fail_next(WSEED_TEST_FAIL_MODE_WRITE);
    dchk("storage: SD -> KEEP mode-write failure rolls back",
         kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_ERR_SD_IO);
    dchk("storage: rolled-back KEEP move leaves SD usable",
         kiss_seed_mode() == WSEED_MODE_SD && seed_loads_as(SD_WORDS));

    // The same failure with the card no longer opening at the rollback: the
    // KEEP file may be the only copy, so it stays and the move is unsure.
    {
        char seedf[256], base[192];
        snprintf(seedf, sizeof seedf, "%s",
                 kiss_sim_path(base, sizeof base, "kiss_seed.txt"));
        kiss_seed_test_fail_next(WSEED_TEST_FAIL_MODE_WRITE);
        platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_READ);
        platform_sd_test_fail_skip(1);             // the move's own load reads
        dchk("storage: no card at rollback: the move is not confirmed",
             kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_ERR_RECOVER);
        dchk("storage: no card at rollback: the KEEP copy stays",
             access(seedf, F_OK) == 0 && seed_loads_as(SD_WORDS));
        dchk("storage: no card at rollback: the retry moves it",
             kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK &&
             kiss_seed_mode() == WSEED_MODE_KEEP && seed_loads_as(SD_WORDS));
        dchk("storage: no card at rollback: back to SD",
             kiss_seed_move_to(WSEED_MODE_SD) == WSEED_OK &&
             kiss_seed_mode() == WSEED_MODE_SD && seed_loads_as(SD_WORDS));
    }

    // A move held in RAM, retried: the retry must finish the cleanup the
    // first try owed, and must never take the card while it may be the
    // only copy.
    {
        static const uint8_t junk[] = { 'n', 'o', 't', '-', 'a', '-', 's', 'e', 'e', 'd' };
        dchk("storage: held: to KEEP",
             kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK);
        kiss_seed_test_fail_next(WSEED_TEST_FAIL_PUBLISH_READ);
        dchk("storage: held: KEEP -> SD not confirmed",
             kiss_seed_move_to(WSEED_MODE_SD) == WSEED_ERR_RECOVER &&
             kiss_seed_unconfirmed() &&
             card_file_is(SDSEED_FILENAME, SD_WORDS));
        platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_WRITE);
        dchk("storage: held: a retry publishes the card it already holds",
             kiss_seed_move_to(WSEED_MODE_SD) == WSEED_OK &&
             !kiss_seed_unconfirmed() && kiss_seed_mode() == WSEED_MODE_SD &&
             card_file_is(SDSEED_FILENAME, SD_WORDS));
        platform_sd_test_fail_next(0);
        dchk("storage: held: to KEEP again",
             kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK);
        kiss_seed_test_fail_next(WSEED_TEST_FAIL_PUBLISH_READ);
        dchk("storage: held: KEEP -> SD not confirmed again",
             kiss_seed_move_to(WSEED_MODE_SD) == WSEED_ERR_RECOVER &&
             kiss_seed_unconfirmed());
        dchk("storage: held: a card that no longer opens",
             platform_sd_write_atomic(SDSEED_FILENAME, junk, sizeof junk) == 0);
        platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_READ);
        platform_sd_test_fail_skip(1);             // the retry's first read
        dchk("storage: held: a retry that does not read back is not confirmed",
             kiss_seed_move_to(WSEED_MODE_SD) == WSEED_ERR_RECOVER &&
             kiss_seed_unconfirmed() && seed_loads_as(SD_WORDS));
        platform_sd_test_fail_next(0);
        dchk("storage: held: and leaves the card it wrote",
             card_file_is(SDSEED_FILENAME, SD_WORDS));
        dchk("storage: held: a clean retry finishes it",
             kiss_seed_move_to(WSEED_MODE_SD) == WSEED_OK &&
             !kiss_seed_unconfirmed() && kiss_seed_mode() == WSEED_MODE_SD &&
             seed_loads_as(SD_WORDS));

        kiss_seed_test_fail_twice(WSEED_TEST_FAIL_VERIFY);
        dchk("storage: held: SD -> KEEP not confirmed",
             kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_ERR_RECOVER &&
             kiss_seed_unconfirmed() &&
             card_file_is(SDSEED_FILENAME, SD_WORDS));
        dchk("storage: held: nor is the first retry",
             kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_ERR_RECOVER &&
             kiss_seed_unconfirmed() &&
             card_file_is(SDSEED_FILENAME, SD_WORDS));
        dchk("storage: held: the retry finishes the move",
             kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK &&
             !kiss_seed_unconfirmed() && kiss_seed_mode() == WSEED_MODE_KEEP &&
             seed_loads_as(SD_WORDS));
        dchk("storage: held: and takes the card it left",
             platform_sd_read(SDSEED_FILENAME, blob2, sizeof blob2, &len2) != 0);
        char cur[256];
        sdp(cur, sizeof cur, SDSEED_FILENAME);
        dchk("storage: held: and the card file is gone", access(cur, F_OK) != 0);

        // From KEEP: a move to SD that could not be confirmed, then back to
        // KEEP. The card copy it may have published goes, and so does its key.
        uint8_t ckey[32], nkey[32];
        kiss_seed_test_fail_next(WSEED_TEST_FAIL_PUBLISH_READ);
        dchk("storage: held: KEEP -> SD not confirmed once more",
             kiss_seed_move_to(WSEED_MODE_SD) == WSEED_ERR_RECOVER &&
             card_file_is(SDSEED_FILENAME, SD_WORDS) &&
             sd_seed_device_key(ckey) == 0);
        dchk("storage: held: back to KEEP finishes",
             kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK &&
             !kiss_seed_unconfirmed() && kiss_seed_mode() == WSEED_MODE_KEEP &&
             seed_loads_as(SD_WORDS));
        errno = 0;
        dchk("storage: held: and takes the card copy",
             access(cur, F_OK) != 0 && errno == ENOENT);
        dchk("storage: held: with its key",
             sd_seed_device_key(nkey) == 0 &&
             memcmp(ckey, nkey, sizeof ckey) != 0);
        memset(ckey, 0, sizeof ckey);
        memset(nkey, 0, sizeof nkey);

        // The same, with another signer's card put in before the move back:
        // its seed file is not this signer's, and stays.
        dchk("storage: held: to SD for the swap",
             kiss_seed_move_to(WSEED_MODE_SD) == WSEED_OK);
        kiss_seed_test_fail_next(WSEED_TEST_FAIL_PUBLISH_READ);
        dchk("storage: held: swap: to KEEP, then to SD not confirmed",
             kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK &&
             kiss_seed_move_to(WSEED_MODE_SD) == WSEED_ERR_RECOVER);
        dchk("storage: held: swap: another signer's card", foreign_put());
        dchk("storage: held: swap: back to KEEP finishes",
             kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK &&
             seed_loads_as(SD_WORDS));
        dchk("storage: held: swap: and leaves that card's file",
             foreign_stays());
        kiss_seed_test_reboot();
        dchk("storage: held: swap: KEEP loads after a reboot",
             seed_loads_as(SD_WORDS));
        dchk("storage: held: swap: card taken out",
             platform_sd_delete(SDSEED_FILENAME) == 0);
        dchk("storage: held: back to SD",
             kiss_seed_move_to(WSEED_MODE_SD) == WSEED_OK &&
             seed_loads_as(SD_WORDS));

        // A card whose file cannot be read when the cleanup asks whose it
        // is: the file stays, and the move says its cleanup is owed.
        platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_READ);
        platform_sd_test_fail_skip(1);             // the move's own load reads
        dchk("storage: unread card: SD -> KEEP reports the cleanup owed",
             kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_ERR_CLEANUP &&
             kiss_seed_mode() == WSEED_MODE_KEEP && seed_loads_as(SD_WORDS));
        platform_sd_test_fail_next(0);
        dchk("storage: unread card: and leaves the file",
             access(cur, F_OK) == 0);
        dchk("storage: unread card: back to SD",
             platform_sd_delete(SDSEED_FILENAME) == 0 &&
             kiss_seed_move_to(WSEED_MODE_SD) == WSEED_OK &&
             seed_loads_as(SD_WORDS));
        // A mode read that fails inside the move's own load, before anything
        // is written: a plain failure, not a copy that did not verify.
        kiss_seed_test_fail_next(WSEED_TEST_FAIL_MODE_READ);
        kiss_seed_test_fail_skip(1);               // the move's own mode read
        dchk("storage: unread mode: a plain failure",
             kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_ERR_SD_IO &&
             kiss_seed_mode() == WSEED_MODE_SD && seed_loads_as(SD_WORDS));
        kiss_seed_test_fail_next(0);
    }

    kiss_seed_test_fail_next(WSEED_TEST_FAIL_MODE_WRITE |
                               WSEED_TEST_FAIL_SEED_REMOVE);
    dchk("storage: failed KEEP rollback is explicit cleanup",
         kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_ERR_CLEANUP);
    dchk("storage: cleanup result has KEEP destination active",
         kiss_seed_mode() == WSEED_MODE_KEEP && seed_loads_as(SD_WORDS));

    // A no-op retry is safe after the destination committed with cleanup.
    dchk("storage: KEEP retry after cleanup", kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK);
    dchk("storage: KEEP words after SD move", seed_loads_as(SD_WORDS));
    dchk("storage: SD file removed after KEEP",
         platform_sd_read(SDSEED_FILENAME, blob2, sizeof blob2, &len2) != 0);

    // A cleanup failure is explicit, but the verified destination is active.
    dchk("storage: KEEP -> SD again", kiss_seed_move_to(WSEED_MODE_SD) == WSEED_OK);
    platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_DELETE);
    dchk("storage: SD -> KEEP reports cleanup failure",
         kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_ERR_CLEANUP);
    dchk("storage: cleanup failure still commits KEEP",
         kiss_seed_mode() == WSEED_MODE_KEEP && seed_loads_as(SD_WORDS));
    platform_sd_test_fail_next(0);
    dchk("storage: remove injected leftover",
         platform_sd_delete(SDSEED_FILENAME) == 0);

    // A file of exactly the read buffer's size is the device's own PSBT
    // ceiling and must load: a full read never sets feof, and the old "bigger
    // than our buffer" test made every exact-size file look too big.
    {
        uint8_t exact[16] = {0x42, 0x13, 0x37, 0x9a, 0x55, 0x01, 0xde, 0xad,
                             0xbe, 0xef, 0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
        uint8_t got16[16];
        size_t n16 = 0;
        dchk("sd: write exact-size file",
             platform_sd_write("exact.psbt", exact, sizeof exact) == 0);
        dchk("sd: exact-size file reads back",
             platform_sd_read("exact.psbt", got16, sizeof got16, &n16) == 0 &&
             n16 == sizeof exact && memcmp(got16, exact, sizeof exact) == 0);
        dchk("sd: one byte of slack refuses a larger file",
             platform_sd_read("exact.psbt", got16, sizeof got16 - 1, &n16) != 0);
        dchk("sd: exact-size file cleaned up",
             platform_sd_delete("exact.psbt") == 0);
        // Only an absent file is "missing": one that cannot be opened is a
        // read failure, which never reads as an empty card.
        char locked[256];
        sdp(locked, sizeof locked, "locked.psbt");
        dchk("sd: an absent file is missing",
             platform_sd_read("locked.psbt", got16, sizeof got16, &n16) == -1);
        // root opens it anyway, so the check runs only as a plain user
        if (geteuid() != 0)
            dchk("sd: a file that cannot be opened is not missing",
                 platform_sd_write("locked.psbt", exact, sizeof exact) == 0 &&
                 chmod(locked, 0) == 0 &&
                 platform_sd_read("locked.psbt", got16, sizeof got16, &n16) == -3);
        else
            printf("SKIP: sd: a file that cannot be opened (running as root)\n");
        (void)chmod(locked, 0600);
        (void)platform_sd_delete("locked.psbt");
    }

    // KEEP -> AMNESIC -> KEEP. The destination is RAM until lock.
    dchk("storage: KEEP -> AMNESIC",
         kiss_seed_move_to(WSEED_MODE_AMNESIC) == WSEED_OK);
    dchk("storage: AMNESIC mode active",
         kiss_seed_mode() == WSEED_MODE_AMNESIC && seed_loads_as(SD_WORDS));
    kiss_seed_forget();
    dchk("storage: AMNESIC forget clears RAM",
         kiss_seed_exists() == 0 &&
         kiss_seed_load(got, sizeof got) == WSEED_ERR_NO_SEED);
    dchk("storage: stage AMNESIC words", kiss_seed_stage(SD_WORDS_ALT) == WSEED_OK);
    dchk("storage: AMNESIC -> KEEP",
         kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK);
    dchk("storage: AMNESIC -> KEEP words", seed_loads_as(SD_WORDS_ALT));

    // SD -> AMNESIC -> SD completes the other two directed transitions.
    dchk("storage: KEEP -> SD for amnesic path",
         kiss_seed_move_to(WSEED_MODE_SD) == WSEED_OK);
    dchk("storage: SD -> AMNESIC",
         kiss_seed_move_to(WSEED_MODE_AMNESIC) == WSEED_OK);
    dchk("storage: SD -> AMNESIC words remain in RAM", seed_loads_as(SD_WORDS_ALT));
    kiss_seed_forget();
    dchk("storage: stage for AMNESIC -> SD", kiss_seed_stage(SD_WORDS) == WSEED_OK);
    {
        // A move whose mode read fails cannot tell whether the mode moved, so
        // the RAM copy stays: with the mode still AMNESIC it is the wallet.
        char modef[256], base[192];
        snprintf(modef, sizeof modef, "%s",
                 kiss_sim_path(base, sizeof base, "kiss_seed_mode.txt"));
        kiss_seed_test_fail_next(WSEED_TEST_FAIL_PUBLISH_READ);
        dchk("storage: unsure AMNESIC -> SD keeps the card",
             kiss_seed_move_to(WSEED_MODE_SD) == WSEED_ERR_RECOVER &&
             card_file_is(SDSEED_FILENAME, SD_WORDS));
        dchk("storage: unsure AMNESIC -> SD keeps the RAM copy",
             file_put(modef, (const uint8_t *)"1", 1) &&
             kiss_seed_mode() == WSEED_MODE_AMNESIC &&
             seed_loads_as(SD_WORDS));
    }
    dchk("storage: AMNESIC -> SD",
         kiss_seed_move_to(WSEED_MODE_SD) == WSEED_OK);
    dchk("storage: AMNESIC -> SD words", seed_loads_as(SD_WORDS));

    // ---- commit outcomes that mean opposite things ----
    //
    // kiss_seed_commit's callers used to read it as "nonzero is failure, throw
    // the staging away". Two of its results do not mean that, and one of them
    // meant the opposite: the staged RAM copy was the only one left.
    //
    // Get to a KEEP wallet first, so the replacement below has a prior wallet
    // to scrub -- which is the only transition that runs the scrub at all.
    dchk("storage: to KEEP for the commit-outcome cases",
         kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK &&
         kiss_seed_mode() == WSEED_MODE_KEEP);

    // The erased-and-could-not-restore case, reproduced rather than described.
    dchk("storage: stage a replacement KEEP wallet",
         kiss_seed_stage(SD_WORDS_ALT) == WSEED_OK);
    kiss_seed_test_fail_next(WSEED_TEST_FAIL_SCRUB);
    dchk("storage: a scrub that erased and could not restore says RECOVER",
         kiss_seed_commit() == WSEED_ERR_RECOVER);
    // Discarding here would be the loss itself, so the seed layer refuses it
    // rather than trusting every caller to remember: the staging survives a
    // discard, and a retry commits it.
    dchk("storage: after RECOVER the staging must be kept",
         kiss_seed_must_keep());
    kiss_seed_discard();
    dchk("storage: a discard after RECOVER keeps the staging",
         kiss_seed_must_keep() && seed_loads_as(SD_WORDS_ALT));
    dchk("storage: other words cannot be staged over it",
         kiss_seed_stage(SD_WORDS) != WSEED_OK && seed_loads_as(SD_WORDS_ALT));
    dchk("storage: the retry after RECOVER commits",
         kiss_seed_commit() == WSEED_OK && !kiss_seed_must_keep() &&
         seed_loads_as(SD_WORDS_ALT));

    // The OTHER way into RECOVER, and the one the first version of this commit
    // missed: storage_write_keep commits the new blob over the old one BEFORE
    // it reads back, so a readback failure on a replacement leaves neither
    // readable. Answering that by discarding is a total loss.
    dchk("storage: a KEEP wallet to replace",
         kiss_seed_store(SD_WORDS) == WSEED_OK && seed_loads_as(SD_WORDS));
    dchk("storage: stage the replacement",
         kiss_seed_stage(SD_WORDS_ALT) == WSEED_OK);
    kiss_seed_test_fail_next(WSEED_TEST_FAIL_VERIFY);
    dchk("storage: a readback failure over a prior wallet says RECOVER",
         kiss_seed_commit() == WSEED_ERR_RECOVER);
    dchk("storage: the retry after a failed readback commits",
         kiss_seed_commit() == WSEED_OK && seed_loads_as(SD_WORDS_ALT));

    // ...and with NO prior wallet the same failure is RECOVER too: the blob
    // was written before the readback failed, so the new wallet may already
    // be in flash, and "nothing was saved" would be false.
    dchk("storage: clear the store", kiss_seed_wipe() == WSEED_OK);
    {
        gw_template_t t;
        memset(&t, 0, sizeof t);
        t.strokes = 2;
        t.set = 1;
        dchk("storage: a word from before the first save",
             gw_stored_set(&t) == 0);
    }
    dchk("storage: stage onto an empty store",
         kiss_seed_stage(SD_WORDS_ALT) == WSEED_OK);
    kiss_seed_test_fail_next(WSEED_TEST_FAIL_VERIFY);
    dchk("storage: a readback failure on a first save keeps the words",
         kiss_seed_commit() == WSEED_ERR_RECOVER && kiss_seed_must_keep());
    dchk("storage: and forgets the word, since the save may have landed",
         !gw_stored_any());
    dchk("storage: the retry of a first save commits",
         kiss_seed_commit() == WSEED_OK && seed_loads_as(SD_WORDS_ALT));

    // A KEEP save that went through and then reported a late failure (an NVS
    // commit error on device) is judged by reading it back.
    {
        gw_template_t t;
        memset(&t, 0, sizeof t);
        t.strokes = 2;
        t.set = 1;
        dchk("storage: late: a word before", gw_stored_set(&t) == 0);
        dchk("storage: late: stage a KEEP replacement",
             kiss_seed_stage(SD_WORDS) == WSEED_OK);
        kiss_seed_test_fail_next(WSEED_TEST_FAIL_KEEP_LATE);
        dchk("storage: late: a failure that reads back is a save",
             kiss_seed_commit() == WSEED_OK && !kiss_seed_must_keep() &&
             seed_loads_as(SD_WORDS));
        dchk("storage: late: and the replaced word goes", !gw_stored_any());
        dchk("storage: late: stage another",
             kiss_seed_stage(SD_WORDS_ALT) == WSEED_OK);
        kiss_seed_test_fail_next(WSEED_TEST_FAIL_KEEP_LATE |
                                 WSEED_TEST_FAIL_VERIFY);
        dchk("storage: late: a failure that does not read back keeps the words",
             kiss_seed_commit() == WSEED_ERR_RECOVER && kiss_seed_must_keep());
        dchk("storage: late: the retry commits",
             kiss_seed_commit() == WSEED_OK && seed_loads_as(SD_WORDS_ALT));
    }

    // A KEEP replacement refused before anything changed: the stored wallet
    // is the old one, so its way in stays.
    {
        gw_template_t t;
        memset(&t, 0, sizeof t);
        t.strokes = 2;
        t.set = 1;
        dchk("storage: rejected: a word before", gw_stored_set(&t) == 0);
        dchk("storage: rejected: stage a KEEP replacement",
             kiss_seed_stage(SD_WORDS) == WSEED_OK);
        kiss_seed_test_fail_next(WSEED_TEST_FAIL_KEEP_REJECT);
        dchk("storage: rejected: a plain failure",
             kiss_seed_commit() == WSEED_ERR_SD_IO && !kiss_seed_must_keep());
        kiss_seed_discard();
        dchk("storage: rejected: the old wallet stays",
             seed_loads_as(SD_WORDS_ALT));
        dchk("storage: rejected: and so does its word", gw_stored_any());
        (void)kiss_duress_forget();
    }

    // Into AMNESIC, an erase that began and then failed: the stored wallet
    // may be gone, so the words are kept, never dropped as "nothing moved".
    kiss_seed_stage_mode(WSEED_MODE_AMNESIC);
    dchk("storage: erase begun: stage AMNESIC setup words",
         kiss_seed_stage(SD_WORDS) == WSEED_OK);
    kiss_seed_test_fail_next(WSEED_TEST_FAIL_MODE_WRITE);
    dchk("storage: erase begun: setup keeps the words",
         kiss_seed_commit() == WSEED_ERR_RECOVER && kiss_seed_must_keep() &&
         seed_loads_as(SD_WORDS));
    dchk("storage: erase begun: the retry finishes it",
         kiss_seed_commit() == WSEED_OK &&
         kiss_seed_mode() == WSEED_MODE_AMNESIC && seed_loads_as(SD_WORDS));
    dchk("storage: erase begun: back to KEEP",
         kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK);
    kiss_seed_test_fail_next(WSEED_TEST_FAIL_MODE_WRITE);
    dchk("storage: erase begun: a move finishes it",
         kiss_seed_move_to(WSEED_MODE_AMNESIC) == WSEED_OK &&
         kiss_seed_mode() == WSEED_MODE_AMNESIC && seed_loads_as(SD_WORDS));
    dchk("storage: erase begun: back to KEEP again",
         kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK);
    kiss_seed_test_fail_twice(WSEED_TEST_FAIL_MODE_WRITE);
    dchk("storage: erase begun: a move that cannot finish is not confirmed",
         kiss_seed_move_to(WSEED_MODE_AMNESIC) == WSEED_ERR_RECOVER);
    dchk("storage: erase begun: and keeps the RAM copy",
         kiss_seed_exists() && seed_loads_as(SD_WORDS));
    dchk("storage: erase begun: which Settings shows as the mode",
         kiss_seed_mode() == WSEED_MODE_AMNESIC);
    dchk("storage: erase begun: and offers to finish",
         kiss_seed_unconfirmed());
    kiss_seed_test_fail_next(WSEED_TEST_FAIL_ERASE_EARLY);
    dchk("storage: erase begun: a later try failing early keeps it",
         kiss_seed_move_to(WSEED_MODE_AMNESIC) == WSEED_ERR_RECOVER &&
         seed_loads_as(SD_WORDS));
    kiss_seed_forget();
    dchk("storage: erase begun: which goes when the session ends",
         !kiss_seed_exists() &&
         kiss_seed_load(got, sizeof got) == WSEED_ERR_NO_SEED &&
         !kiss_seed_unconfirmed());

    // The first try began the erase, the retry failed before its own: the
    // first result stands, and the RAM copy stays.
    dchk("storage: erase begun: a KEEP wallet again",
         kiss_seed_store(SD_WORDS) == WSEED_OK && seed_loads_as(SD_WORDS));
    kiss_seed_test_fail_next(WSEED_TEST_FAIL_ERASE_EARLY |
                             WSEED_TEST_FAIL_MODE_WRITE);
    kiss_seed_test_fail_skip(1);            // the first try's early check
    dchk("storage: erase begun: a retry failing early keeps the RAM copy",
         kiss_seed_move_to(WSEED_MODE_AMNESIC) == WSEED_ERR_RECOVER &&
         seed_loads_as(SD_WORDS));
    dchk("storage: erase begun: a clean retry finishes the move",
         kiss_seed_move_to(WSEED_MODE_AMNESIC) == WSEED_OK &&
         kiss_seed_mode() == WSEED_MODE_AMNESIC && seed_loads_as(SD_WORDS));
    kiss_seed_test_fail_next(WSEED_TEST_FAIL_ERASE_EARLY);
    dchk("storage: erase begun: a finished move is not run again",
         kiss_seed_move_to(WSEED_MODE_AMNESIC) == WSEED_OK);
    kiss_seed_test_fail_next(0);
    dchk("storage: erase begun: back to KEEP from there",
         kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK);

    // From the RAM copy, moving back to KEEP writes it, and it survives a
    // reboot.
    kiss_seed_test_fail_twice(WSEED_TEST_FAIL_MODE_WRITE);
    dchk("storage: RAM copy: an unfinished move",
         kiss_seed_move_to(WSEED_MODE_AMNESIC) == WSEED_ERR_RECOVER);
    dchk("storage: RAM copy: a move to KEEP writes it",
         kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK &&
         kiss_seed_mode() == WSEED_MODE_KEEP && seed_loads_as(SD_WORDS));
    kiss_seed_test_reboot();
    dchk("storage: RAM copy: and it loads after a reboot",
         seed_loads_as(SD_WORDS));

    // From the RAM copy, a move to SD whose mode write fails: the stored
    // copy may be gone, so the card it wrote stays.
    kiss_seed_test_fail_twice(WSEED_TEST_FAIL_MODE_WRITE);
    dchk("storage: RAM copy: an unfinished move again",
         kiss_seed_move_to(WSEED_MODE_AMNESIC) == WSEED_ERR_RECOVER);
    kiss_seed_test_fail_next(WSEED_TEST_FAIL_MODE_WRITE);
    dchk("storage: RAM copy: a move to SD that cannot publish is not confirmed",
         kiss_seed_move_to(WSEED_MODE_SD) == WSEED_ERR_RECOVER &&
         kiss_seed_unconfirmed() && seed_loads_as(SD_WORDS));
    kiss_seed_test_fail_next(0);
    dchk("storage: RAM copy: and keeps the card it wrote",
         card_file_is(SDSEED_FILENAME, SD_WORDS));
    dchk("storage: RAM copy: the retry finishes it",
         kiss_seed_move_to(WSEED_MODE_SD) == WSEED_OK &&
         kiss_seed_mode() == WSEED_MODE_SD && seed_loads_as(SD_WORDS));
    dchk("storage: RAM copy: back to KEEP",
         kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK &&
         seed_loads_as(SD_WORDS));

    // From the RAM copy, a new wallet takes over: the old RAM copy must not
    // come back as the wallet, before or after a reboot.
    kiss_seed_test_fail_twice(WSEED_TEST_FAIL_MODE_WRITE);
    dchk("storage: RAM copy: another unfinished move",
         kiss_seed_move_to(WSEED_MODE_AMNESIC) == WSEED_ERR_RECOVER);
    kiss_seed_stage_mode(WSEED_MODE_KEEP);
    dchk("storage: RAM copy: stage a different wallet",
         kiss_seed_stage(SD_WORDS_ALT) == WSEED_OK);
    dchk("storage: RAM copy: the new wallet is the one that loads",
         kiss_seed_commit() == WSEED_OK && seed_loads_as(SD_WORDS_ALT));
    kiss_seed_test_reboot();
    dchk("storage: RAM copy: and after a reboot",
         seed_loads_as(SD_WORDS_ALT));

    // AMNESIC setup, then one failed mode read while the session opens: the
    // words are this session's wallet, decided in RAM, and stay available.
    dchk("storage: AMNESIC open: another signer's card in the slot",
         foreign_put());
    dchk("storage: AMNESIC open: from an empty store",
         kiss_seed_wipe() == WSEED_OK && !kiss_seed_exists());
    dchk("storage: AMNESIC open: the wipe leaves that card's file",
         foreign_stays());
    kiss_seed_stage_mode(WSEED_MODE_AMNESIC);
    dchk("storage: AMNESIC open: setup commits",
         kiss_seed_stage(SD_WORDS) == WSEED_OK &&
         kiss_seed_commit() == WSEED_OK &&
         kiss_seed_mode() == WSEED_MODE_AMNESIC);
    dchk("storage: AMNESIC open: and so does the AMNESIC setup",
         foreign_stays());
    kiss_seed_test_fail_next(WSEED_TEST_FAIL_MODE_READ);
    dchk("storage: AMNESIC open: a failed mode read still loads them",
         seed_loads_as(SD_WORDS) && kiss_seed_mode() == WSEED_MODE_AMNESIC);
    kiss_seed_test_fail_next(WSEED_TEST_FAIL_MODE_READ);
    dchk("storage: AMNESIC open: a failed mode read still opens",
         kiss_session_open(NULL) == 0 && seed_loads_as(SD_WORDS));
    kiss_seed_test_fail_next(0);
    // An open that failed for any other reason: setup keeps the words staged
    // across the close, and the retry saves them.
    dchk("storage: AMNESIC open: the words go back to staging",
         kiss_seed_keep_active() == 0 && kiss_seed_must_keep());
    kiss_session_close();
    kiss_seed_discard();
    dchk("storage: AMNESIC open: the close and a discard keep them",
         kiss_seed_must_keep() && seed_loads_as(SD_WORDS));
    dchk("storage: AMNESIC open: the retry saves them",
         kiss_seed_commit() == WSEED_OK && !kiss_seed_must_keep() &&
         kiss_seed_mode() == WSEED_MODE_AMNESIC && seed_loads_as(SD_WORDS));
    // The session's history goes with the words into storage.
    {
        static const uint8_t hfp[4] = { 0x0b, 0xad, 0xf0, 0x0d };
        const int enc = kiss_seed_flash_encrypted();
        kiss_seed_test_set_flash_encrypted(1);
        kiss_usage_wipe();
        kiss_usage_mark(hfp, 0, WSCRIPT_NATIVE, 5);
        dchk("storage: AMNESIC open: a move to KEEP",
             kiss_seed_move_to(WSEED_MODE_KEEP) == WSEED_OK);
        kiss_usage_forget_session();
        dchk("storage: AMNESIC open: keeps the receive history",
             kiss_usage_high(hfp, 0, WSCRIPT_NATIVE) == 5);
        kiss_usage_wipe();
        kiss_seed_test_set_flash_encrypted(enc);
        dchk("storage: AMNESIC open: and back to AMNESIC",
             kiss_seed_move_to(WSEED_MODE_AMNESIC) == WSEED_OK &&
             seed_loads_as(SD_WORDS));
        dchk("storage: AMNESIC open: which leaves that card's file too",
             foreign_stays() && platform_sd_delete(SDSEED_FILENAME) == 0);
    }
    // A lock whose mode read fails still ends the RAM wallet.
    kiss_seed_test_fail_next(WSEED_TEST_FAIL_MODE_READ);
    kiss_seed_forget();
    kiss_seed_test_fail_next(0);
    dchk("storage: AMNESIC open: a lock with a failed mode read ends it",
         !kiss_seed_exists() &&
         kiss_seed_load(got, sizeof got) == WSEED_ERR_NO_SEED);
    // An import that cannot read the mode does not stage into it.
    kiss_seed_test_fail_next(WSEED_TEST_FAIL_MODE_READ);
    dchk("storage: AMNESIC open: an import with a failed mode read refuses",
         kiss_seed_stage(SD_WORDS) != WSEED_OK && !kiss_seed_must_keep() &&
         kiss_seed_load(got, sizeof got) == WSEED_ERR_NO_SEED);
    kiss_seed_test_fail_next(0);
    kiss_seed_discard();

    // Hand the file back the state it had before this block: an SD wallet with
    // its card present, which is what the wipe cases below start from.
    dchk("storage: restore the SD wallet after the RECOVER case",
         kiss_seed_store(SD_WORDS) == WSEED_OK &&
         kiss_seed_move_to(WSEED_MODE_SD) == WSEED_OK &&
         seed_loads_as(SD_WORDS));

    // WIPE is complete once the only device key is destroyed, even if deleting
    // the now-useless ciphertext fails. Prove that first with a present card.
    size_t old_blob_len = 0;
    uint8_t old_blob[SDSEED_MAX_BLOB], old_key[32], new_key[32];
    dchk("storage: capture card before delete-failure wipe",
         platform_sd_read(SDSEED_FILENAME, old_blob, sizeof old_blob,
                          &old_blob_len) == 0 &&
         sd_seed_device_key(old_key) == 0);
    platform_sd_test_fail_next(PLATFORM_SD_TEST_FAIL_DELETE);
    dchk("storage: wipe succeeds when card delete fails",
         kiss_seed_wipe() == WSEED_OK);
    dchk("storage: delete-failure wipe resets to empty KEEP",
         kiss_seed_mode() == WSEED_MODE_KEEP && kiss_seed_exists() == 0);
    dchk("storage: delete-failure wipe rotates device key",
         sd_seed_device_key(new_key) == 0 &&
         memcmp(old_key, new_key, sizeof old_key) != 0);
    memset(got, 'x', sizeof got);
    dchk("storage: leftover card cannot decrypt after wipe",
         sd_seed_open(new_key, old_blob, old_blob_len, got, sizeof got) != 0);
    dchk("storage: delete leftover after wipe test",
         platform_sd_delete(SDSEED_FILENAME) == 0);

    // A card elsewhere cannot be deleted either. Reinsert its captured blob
    // under the newly generated key: authentication must still fail.
    dchk("storage: restore KEEP for absent-card wipe",
         kiss_seed_store(SD_WORDS) == WSEED_OK);
    dchk("storage: restore SD for absent-card wipe",
         kiss_seed_move_to(WSEED_MODE_SD) == WSEED_OK);
    dchk("storage: capture card before absent-card wipe",
         platform_sd_read(SDSEED_FILENAME, old_blob, sizeof old_blob,
                          &old_blob_len) == 0 &&
         sd_seed_device_key(old_key) == 0);
    platform_sd_test_set_present(0);
    dchk("storage: wipe succeeds with card absent", kiss_seed_wipe() == WSEED_OK);
    dchk("storage: wipe resets to empty KEEP",
         kiss_seed_mode() == WSEED_MODE_KEEP && kiss_seed_exists() == 0);
    platform_sd_test_set_present(1);
    dchk("storage: wipe generated key is different",
         sd_seed_device_key(new_key) == 0 &&
         memcmp(old_key, new_key, sizeof old_key) != 0);
    memset(got, 'x', sizeof got);
    dchk("storage: absent card copy no longer decrypts",
         sd_seed_open(new_key, old_blob, old_blob_len, got, sizeof got) != 0);
    dchk("storage: unreadable old card leaks no words", all_zero(got, sizeof got));
    dchk("storage: delete reinserted invalidated card",
         platform_sd_delete(SDSEED_FILENAME) == 0);

    // Authenticated corruption is distinct from absence and still cannot make
    // an SD-configured signer look factory fresh.
    dchk("storage: restore KEEP for corruption test",
         kiss_seed_store(SD_WORDS) == WSEED_OK);
    dchk("storage: move corruption fixture to SD",
         kiss_seed_move_to(WSEED_MODE_SD) == WSEED_OK);
    static const uint8_t junk[] = { 'n', 'o', 't', '-', 'a', '-', 's', 'e', 'e', 'd' };
    dchk("storage: overwrite card with authenticated-invalid bytes",
         platform_sd_write_atomic(SDSEED_FILENAME, junk, sizeof junk) == 0);
    memset(got, 'x', sizeof got);
    dchk("storage: corrupt card is distinct",
         kiss_seed_load(got, sizeof got) == WSEED_ERR_SD_CORRUPT);
    dchk("storage: corrupt card still counts configured",
         kiss_seed_exists() == 1);
    dchk("storage: corrupt-card load clears output", all_zero(got, sizeof got));

    test_keep_tag();

    // Leave the suite's canonical development mnemonic in KEEP.
    dchk("storage: final wipe", kiss_seed_wipe() == WSEED_OK);
    dchk("storage: restore dev words for suite",
         kiss_seed_store(SD_WORDS) == WSEED_OK);
    memset(move_key, 0, sizeof move_key);
    memset(same_key, 0, sizeof same_key);
    memset(old_blob, 0, sizeof old_blob);
    memset(old_key, 0, sizeof old_key);
    memset(new_key, 0, sizeof new_key);

    return dfails;
}
