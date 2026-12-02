// See kiss_duress.h. Two halves, both deliberately dependency-light:
//
//   * the judgment -- which signer a finished drawing opens, pure, so the
//     desktop test runner decides it exactly as the device does
//   * the YubiKey record and the one-time move from older builds -- NVS
//     namespace "kiss" on device, RAM on host builds
//
// The screens live in kiss_duress_ui.c and kiss_word_ui.c so that this file
// stays linkable into /tmp/kisstest without dragging LVGL in behind it.
#include "kiss_duress.h"

#include <string.h>

// SHA-256 from the copy bundled with components/cUR, which the device, the
// host tests and the UI simulator all link; the simulator has no libwally.
#include "sha256/sha256.h"

#include "kiss_gword.h"
#include "kiss_wipe.h"

// ---- the judgment ----------------------------------------------------------
//
// Volatile: the YubiKey watch sets it on the card worker's core while the
// game reads it on the UI's.
static volatile bool s_key_seen;

void kiss_duress_key_seen(bool matched) { s_key_seen = matched; }
bool kiss_duress_key_present(void) { return s_key_seen; }

int kiss_duress_judge(bool word, bool cover)
{
    // KISS first, and whatever else the drawing also read as: a drawing that
    // is both must open the side that is safe to open in front of anyone.
    if (cover)
        return WDR_DECOY;
    if (!word)
        return WDR_NONE;
    // The owner's word. With a YubiKey set it needs the key too, and without
    // the key it opens the decoy, the same as KISS, so a missing key looks
    // like nothing at all. A record that will not read reads as set.
    if (kiss_duress_key_mode() == WDK_OFF)
        return WDR_REAL;
    return s_key_seen ? WDR_REAL : WDR_DECOY;
}

// ---- the YubiKey record ----------------------------------------------------

static void salted(const uint8_t salt[16], const uint8_t *msg, size_t len,
                   uint8_t out[32])
{
    uint8_t buf[16 + 128];
    if (len > sizeof buf - 16) len = sizeof buf - 16;   // an xpub is 111
    memcpy(buf, salt, 16);
    memcpy(buf + 16, msg, len);
    CRYAL_SHA256_CTX c;
    ur_bundled_sha256_init(&c);
    ur_bundled_sha256_update(&c, buf, 16 + len);
    ur_bundled_sha256_final(&c, out);
    kiss_wipe(&c, sizeof c);
    kiss_wipe(buf, sizeof buf);
}

static bool ct_eq32(const uint8_t a[32], const uint8_t b[32])
{
    uint8_t d = 0;
    for (int i = 0; i < 32; i++) d |= a[i] ^ b[i];
    return d == 0;
}

int kiss_duress_key_make(kiss_duress_key_t *rec, const uint8_t *cred,
                         size_t cred_len, const uint8_t hsalt[32],
                         const uint8_t answer[32], const char *xpub,
                         void (*rng)(uint8_t *, size_t))
{
    if (!rec || !cred || cred_len < WDK_CRED_MIN || cred_len > WDK_CRED_MAX ||
        !hsalt || !answer || !xpub || !rng)
        return -1;
    size_t xl = strlen(xpub);
    if (xl == 0 || xl > 128)
        return -1;
    memset(rec, 0, sizeof *rec);
    memcpy(rec->cred, cred, cred_len);
    rec->cred_len = (uint8_t)cred_len;
    memcpy(rec->hsalt, hsalt, sizeof rec->hsalt);
    rng(rec->salt, sizeof rec->salt);
    rng(rec->xsalt, sizeof rec->xsalt);
    salted(rec->salt, answer, 32, rec->answer_hash);
    salted(rec->xsalt, (const uint8_t *)xpub, xl, rec->xpub_hash);
    return 0;
}

bool kiss_duress_key_answer_ok(const kiss_duress_key_t *rec,
                               const uint8_t answer[32])
{
    if (!rec || !answer) return false;
    uint8_t h[32];
    salted(rec->salt, answer, 32, h);
    bool ok = ct_eq32(h, rec->answer_hash);
    kiss_wipe(h, sizeof h);
    return ok;
}

bool kiss_duress_key_xpub_ok(const kiss_duress_key_t *rec, const char *xpub)
{
    if (!rec || !xpub) return false;
    size_t xl = strlen(xpub);
    if (xl == 0 || xl > 128) return false;
    uint8_t h[32];
    salted(rec->xsalt, (const uint8_t *)xpub, xl, h);
    bool ok = ct_eq32(h, rec->xpub_hash);
    kiss_wipe(h, sizeof h);
    return ok;
}

// Stored as one blob, the mode byte first, so mode and record are written in
// the same commit and can never disagree. A record whose credential length is
// out of range is damage.
typedef struct {
    uint8_t mode;
    kiss_duress_key_t rec;
} key_blob_t;

// WDK_ON, or the "word and swipe" value a bench build of the YubiKey option
// wrote, which means the same thing now.
#define WDK_ON_OLD 1

static bool blob_ok(const key_blob_t *b)
{
    return (b->mode == WDK_ON || b->mode == WDK_ON_OLD) &&
           b->rec.cred_len >= WDK_CRED_MIN && b->rec.cred_len <= WDK_CRED_MAX;
}


#ifdef ESP_PLATFORM
#include "nvs.h"

// The YubiKey record: one blob, so its mode and its record share a commit.
// Like K_REAL it is absent from KEEP_KEYS, so a wipe takes it.
#define K_KEY  "gkey"

static int key_blob_read(key_blob_t *b)
{
    memset(b, 0, sizeof *b);
    nvs_handle_t h;
    esp_err_t oe = nvs_open("kiss", NVS_READONLY, &h);
    if (oe == ESP_ERR_NVS_NOT_FOUND)
        return 0;                       // no namespace yet: nothing set
    if (oe != ESP_OK) {
        // Storage that will not open is not "no key": read as set, so the
        // word opens the decoy rather than the keyboard.
        b->mode = WDK_ON;
        return -1;
    }
    size_t len = sizeof *b;
    esp_err_t e = nvs_get_blob(h, K_KEY, b, &len);
    nvs_close(h);
    if (e == ESP_ERR_NVS_NOT_FOUND)
        return 0;
    if (e != ESP_OK || len != sizeof *b || !blob_ok(b)) {
        // Something is stored and it is not a record this build can read.
        // That is damage, never "off": it fails closed, to the decoy.
        memset(b, 0, sizeof *b);
        b->mode = WDK_ON;
        return -1;
    }
    return 0;
}

int kiss_duress_key_mode(void)
{
    key_blob_t b;
    (void)key_blob_read(&b);
    int m = b.mode == WDK_OFF ? WDK_OFF : WDK_ON;
    kiss_wipe(&b, sizeof b);
    return m;
}

int kiss_duress_key_get(kiss_duress_key_t *out)
{
    key_blob_t b;
    int rc = key_blob_read(&b);
    if (rc == 0 && b.mode != WDK_OFF && out)
        *out = b.rec;
    rc = (rc == 0 && b.mode != WDK_OFF) ? 0 : -1;
    kiss_wipe(&b, sizeof b);
    return rc;
}

int kiss_duress_key_set(int mode, const kiss_duress_key_t *rec)
{
    if (mode != WDK_OFF && mode != WDK_ON)
        return -1;
    key_blob_t b;
    memset(&b, 0, sizeof b);
    if (mode != WDK_OFF) {
        if (!rec)
            return -1;
        b.mode = (uint8_t)mode;
        b.rec = *rec;
        if (!blob_ok(&b)) {
            kiss_wipe(&b, sizeof b);
            return -1;
        }
    }
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK) {
        kiss_wipe(&b, sizeof b);
        return -1;
    }
    esp_err_t e = mode == WDK_OFF ? nvs_erase_key(h, K_KEY)
                                  : nvs_set_blob(h, K_KEY, &b, sizeof b);
    if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
    int rc = (e == ESP_OK && nvs_commit(h) == ESP_OK) ? 0 : -1;
    nvs_close(h);
    kiss_wipe(&b, sizeof b);
    return rc;
}

// What older builds stored for the way in: the swipe after KISS, and a word
// made of marks. Neither means anything now. The drawn word stored by an
// older build meant "the decoy", and under this rule it would open the
// passphrase keyboard, so it goes too and the owner writes a new one.
#define K_OLD_SWIPE "greal"
#define K_OLD_MARKS "gword"
// The drawn word's old slot. New words live under another key (kiss_gword.c),
// so this migration can run again after any fault without touching them.
#define K_OLD_DRAWN "gwtpl"
#define K_WAYIN_VER "gwayin"
// 3: builds at 2 already kept the new rule's word under "gwtpl"; this build
// reads only "gwown", so a device at 2 still has an old slot to erase, and
// the owner a word to write again.
#define WAYIN_VER   3
// Set by the migration on a device that had seed words, cleared once the
// owner has seen the notice. Not kept across a wipe: no seed, no notice.
#define K_WAYIN_NOTE "gwnote"

bool kiss_duress_migrate(bool tell_owner)
{
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK)
        return false;
    uint8_t v = 0;
    if (nvs_get_u8(h, K_WAYIN_VER, &v) == ESP_OK && v >= WAYIN_VER) {
        nvs_close(h);
        return false;
    }
    // Everything old goes first and the marker last, so a power cut in
    // between runs the whole migration again on the next boot. None of these
    // keys is read by this build, so a migration that fails leaves nothing
    // that opens anything, and one that runs twice erases nothing new.
    static const char *const OLD[] = { K_OLD_SWIPE, K_OLD_MARKS, K_OLD_DRAWN };
    bool ok = true;
    for (size_t i = 0; i < sizeof OLD / sizeof OLD[0]; i++) {
        esp_err_t e = nvs_erase_key(h, OLD[i]);
        if (e != ESP_OK && e != ESP_ERR_NVS_NOT_FOUND) ok = false;
    }
    ok = ok && nvs_commit(h) == ESP_OK;
    if (!ok) {
        nvs_close(h);
        return false;
    }
    if (tell_owner)
        ok = nvs_set_u8(h, K_WAYIN_NOTE, 1) == ESP_OK;
    ok = ok && nvs_set_u8(h, K_WAYIN_VER, WAYIN_VER) == ESP_OK &&
         nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

bool kiss_duress_notice_owed(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open("kiss", NVS_READONLY, &h) != ESP_OK)
        return false;
    bool owed = nvs_get_u8(h, K_WAYIN_NOTE, &v) == ESP_OK && v;
    nvs_close(h);
    return owed;
}

void kiss_duress_notice_done(void)
{
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK)
        return;
    (void)nvs_erase_key(h, K_WAYIN_NOTE);
    (void)nvs_commit(h);
    nvs_close(h);
}

// The word and the YubiKey go with the seed: a wiped device must not answer
// to the previous owner's way in.
int kiss_duress_forget(void)
{
    s_key_seen = false;
    // The word first, and the YubiKey only once the word is gone: a word left
    // behind with its YubiKey requirement removed would open the keyboard on
    // its own.
    if (gw_stored_set(NULL) != 0) return -1;
    return kiss_duress_key_set(WDK_OFF, NULL) == 0 ? 0 : -1;
}

#else   // host (sim + desktop tests)

static key_blob_t s_key;
static bool s_key_damaged;      // test seam: a stored record that will not read

void kiss_duress_key_sim_damage(void) { s_key_damaged = true; }

int kiss_duress_key_mode(void)
{
    return s_key_damaged ? WDK_ON : (s_key.mode ? WDK_ON : WDK_OFF);
}

int kiss_duress_key_get(kiss_duress_key_t *out)
{
    if (s_key_damaged || s_key.mode == WDK_OFF)
        return -1;
    if (out) *out = s_key.rec;
    return 0;
}

int kiss_duress_key_set(int mode, const kiss_duress_key_t *rec)
{
    if (mode != WDK_OFF && mode != WDK_ON)
        return -1;
    key_blob_t b;
    memset(&b, 0, sizeof b);
    if (mode != WDK_OFF) {
        if (!rec)
            return -1;
        b.mode = (uint8_t)mode;
        b.rec = *rec;
        if (!blob_ok(&b))
            return -1;
    }
    s_key = b;
    s_key_damaged = false;
    return 0;
}


static bool s_migrated, s_note;
bool kiss_duress_migrate(bool tell_owner)
{
    // The old keys have no host model; the new word is never touched here.
    if (s_migrated) return false;
    s_migrated = true;
    s_note = tell_owner;
    return true;
}
bool kiss_duress_notice_owed(void) { return s_note; }
void kiss_duress_notice_done(void) { s_note = false; }

int kiss_duress_forget(void)
{
    s_key_seen = false;
    if (gw_stored_set(NULL) != 0) return -1;
    memset(&s_key, 0, sizeof s_key);
    s_key_damaged = false;
    return 0;
}

#endif
