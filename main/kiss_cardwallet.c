// The wallet on a Satochip card. See kiss_cardwallet.h.
#include "kiss_cardwallet.h"

#include <string.h>

#include <wally_core.h>
#include <wally_crypto.h>

#include "kiss_satochip.h"
#include "kiss_seedkeeper.h"
#include "kiss_wipe.h"

#define H(x) (BIP32_INITIAL_HARDENED_CHILD + (x))

static const uint32_t PURPOSES[3] = { 44, 49, 84 };

static kiss_satocard s_card;
static kiss_sc_applet s_applet;         // which applet this session talks to
static bool s_connected;
static bool s_active;
static bool s_new;                      // no card was remembered at connect
static uint8_t s_known[65];             // the remembered card's authentikey
static uint8_t s_fp[4];
static struct ext_key s_acct[3][2];     // [purpose][coin]
static bool s_acct_ok[3][2];
// SeedKeeper: the entries this signer can turn into seed words.
#define SK_MAX 16
static kiss_sk_header s_sk[SK_MAX];
static int s_sk_n;

// ---- the remembered card ----
// Its authentikey, a public key: nothing secret, but changing it is what
// lets another card in, so only the owner's USE THIS CARD and FORGET OLD
// CARD write it. In the "kiss" namespace and outside kiss_seed.c's
// KEEP_KEYS, so the full wipe takes it; replacing a KEEP seed carries it
// across (storage_scrub_keep). One per applet: each install has a
// key of its own, so a card carrying both applets is two cards here.
enum { KNOWN_NO, KNOWN_YES, KNOWN_ERR };
#ifdef ESP_PLATFORM
#include "nvs.h"
static const char *const K_CARD[2] = { "cardak", "skcardak" };

// KNOWN_YES, KNOWN_NO, or KNOWN_ERR when the store could not say: only a
// store that says "none" lets a card in as new.
static int known_get_as(kiss_sc_applet a, uint8_t out[65])
{
    nvs_handle_t h;
    esp_err_t e = nvs_open("kiss", NVS_READONLY, &h);
    if (e == ESP_ERR_NVS_NOT_FOUND)
        return KNOWN_NO;                 // the namespace was never written
    if (e != ESP_OK)
        return KNOWN_ERR;
    size_t len = 65;
    e = nvs_get_blob(h, K_CARD[a], out, &len);
    nvs_close(h);
    if (e == ESP_ERR_NVS_NOT_FOUND)
        return KNOWN_NO;
    if (e != ESP_OK || len != 65 || out[0] != 0x04)
        return KNOWN_ERR;
    return KNOWN_YES;
}

static int known_set_as(kiss_sc_applet a, const uint8_t *k65)
{
    nvs_handle_t h;
    if (nvs_open("kiss", NVS_READWRITE, &h) != ESP_OK)
        return -1;
    esp_err_t e = k65 ? nvs_set_blob(h, K_CARD[a], k65, 65) : nvs_erase_key(h, K_CARD[a]);
    if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;  // forgetting nothing is done
    int rc = (e == ESP_OK && nvs_commit(h) == ESP_OK) ? 0 : -1;
    nvs_close(h);
    return rc;
}
#else
static uint8_t s_host_known[2][65];
static bool s_host_set[2];
static bool s_host_fail;
static bool s_host_get_fail;

static int known_get_as(kiss_sc_applet a, uint8_t out[65])
{
    if (s_host_get_fail)
        return KNOWN_ERR;
    if (s_host_set[a])
        memcpy(out, s_host_known[a], 65);
    return s_host_set[a] ? KNOWN_YES : KNOWN_NO;
}

static int known_set_as(kiss_sc_applet a, const uint8_t *k65)
{
    if (s_host_fail) {
        s_host_fail = false;
        return -1;
    }
    s_host_set[a] = k65 != NULL;
    if (k65) memcpy(s_host_known[a], k65, 65);
    else     memset(s_host_known[a], 0, 65);
    return 0;
}

void kiss_cardwallet_test_fail_save(void) { s_host_fail = true; }
void kiss_cardwallet_test_fail_read(bool on) { s_host_get_fail = on; }
bool kiss_cardwallet_test_remembered(void) { return s_host_set[0] || s_host_set[1]; }
bool kiss_cardwallet_test_remembered_as(kiss_sc_applet a) { return s_host_set[a]; }
#endif

static int known_get(uint8_t out[65]) { return known_get_as(s_applet, out); }
static int known_set(const uint8_t *k65) { return known_set_as(s_applet, k65); }

static int purpose_index(uint32_t purpose)
{
    for (int i = 0; i < 3; i++)
        if (PURPOSES[i] == purpose)
            return i;
    return -1;
}

void kiss_cardwallet_close(void)
{
    kiss_satocard_close(&s_card);
    s_connected = false;
    s_active = false;
    s_new = false;
    memset(s_known, 0, sizeof s_known);
    kiss_wipe(s_fp, sizeof s_fp);
    kiss_wipe(s_acct, sizeof s_acct);
    memset(s_acct_ok, 0, sizeof s_acct_ok);
    memset(s_sk, 0, sizeof s_sk);
    s_sk_n = 0;
    s_applet = SC_APPLET_SATOCHIP;
}

int kiss_cardwallet_connect(kiss_sc_xfer_fn xfer, void *ctx, kiss_sc_rng_fn rng,
                            int *pin_tries)
{
    return kiss_cardwallet_connect_as(SC_APPLET_SATOCHIP, xfer, ctx, rng, pin_tries);
}

int kiss_cardwallet_connect_as(kiss_sc_applet applet, kiss_sc_xfer_fn xfer,
                               void *ctx, kiss_sc_rng_fn rng, int *pin_tries)
{
    kiss_cardwallet_close();
    if (applet != SC_APPLET_SATOCHIP && applet != SC_APPLET_SEEDKEEPER)
        return SC_ERR_ORDER;
    s_applet = applet;
    kiss_satocard_init(&s_card, applet, xfer, ctx, rng);
    int rc = kiss_satocard_open(&s_card);
    if (rc != SC_OK) {
        kiss_cardwallet_close();
        return rc;
    }
    // Before anything else and before the PIN: a remembered card must be
    // the one that signed this channel.
    int known = known_get(s_known);
    if (known == KNOWN_ERR) {             // cannot tell: never treat it as new
        kiss_cardwallet_close();
        return SC_ERR_MEMORY;
    }
    s_new = known == KNOWN_NO;
    if (!s_new && !kiss_satocard_channel_signed_by(&s_card, s_known)) {
        kiss_cardwallet_close();
        return SC_ERR_OTHER_CARD;
    }
    if (applet == SC_APPLET_SATOCHIP && !s_card.seeded) {
        kiss_cardwallet_close();
        return SC_ERR_SETUP;          // a Satochip with no wallet on it yet
    }
    if (pin_tries)
        *pin_tries = s_card.pin_tries;
    s_connected = true;
    return SC_OK;
}

// hash160 of a compressed public key, the first 4 bytes of which are a
// BIP32 fingerprint.
static void hash160(const uint8_t pub33[33], uint8_t out[20])
{
    (void)wally_hash160(pub33, 33, out, 20);
}

static int read_keys(void (*progress)(int, int))
{
    const int total = 13;
    int done = 0;
    uint8_t pub[33], cc[32], h[20], parent160[20];

    int rc = kiss_satochip_pubkey(&s_card, NULL, 0, pub, cc);
    if (rc != SC_OK)
        return rc;
    hash160(pub, h);
    memcpy(s_fp, h, 4);
    if (progress) progress(++done, total);

    for (int p = 0; p < 3; p++) {
        for (int coin = 0; coin < 2; coin++) {
            uint32_t path[3] = { H(PURPOSES[p]), H((uint32_t)coin), H(0) };
            rc = kiss_satochip_pubkey(&s_card, path, 2, pub, cc);
            if (rc != SC_OK)
                return rc;
            hash160(pub, parent160);
            if (progress) progress(++done, total);
            rc = kiss_satochip_pubkey(&s_card, path, 3, pub, cc);
            if (rc != SC_OK)
                return rc;
            hash160(pub, h);
            if (bip32_key_init(coin ? BIP32_VER_TEST_PUBLIC : BIP32_VER_MAIN_PUBLIC,
                               3, H(0), cc, 32, pub, 33, NULL, 0, h, 20,
                               parent160, 20, &s_acct[p][coin]) != WALLY_OK)
                return SC_ERR_PROTOCOL;
            s_acct_ok[p][coin] = true;
            if (progress) progress(++done, total);
        }
    }
    return SC_OK;
}

// SeedKeeper: keep the entries that hold seed words this signer can read.
static int list_seeds(void)
{
    kiss_sk_header all[SK_MAX];
    int n = 0;
    int rc = kiss_sk_list(&s_card, all, SK_MAX, &n);
    if (rc != SC_OK)
        return rc;
    s_sk_n = 0;
    for (int i = 0; i < n; i++)
        if (kiss_sk_loadable(&all[i]))
            s_sk[s_sk_n++] = all[i];
    return SC_OK;
}

int kiss_cardwallet_unlock(const char *pin, size_t pin_len, int *tries_left,
                           void (*progress)(int done, int total))
{
    if (!s_connected)
        return SC_ERR_ORDER;
    int rc = kiss_satocard_verify_pin(&s_card, pin, pin_len, tries_left);
    if (rc == SC_ERR_PIN)
        return rc;                     // the card is still open for another try
    if (rc == SC_OK)
        rc = kiss_satocard_genuine(&s_card);
    // The owner's choice: only cards flashed with Satochip-DIY, never a
    // store-bought one. A certified card is the one kind that can be told
    // apart; one that hides its certificate looks DIY and goes on, under
    // the card memory and the new card confirmation.
    if (rc == SC_OK && !s_card.diy)
        rc = SC_ERR_STORE_CARD;
    // The genuine check bound its key to this channel, which connect checked
    // against the remembered key: they agree, or this is not that card.
    if (rc == SC_OK && !s_new && memcmp(s_card.authentikey, s_known, 65) != 0)
        rc = SC_ERR_OTHER_CARD;
    if (rc == SC_OK)
        rc = s_applet == SC_APPLET_SATOCHIP ? read_keys(progress) : list_seeds();
    if (rc != SC_OK) {
        kiss_cardwallet_close();
        return rc;
    }
    s_active = true;
    return SC_OK;
}

// A new card is open but not yet the owner's: until USE THIS CARD saves it,
// it gives no keys, signatures or seed words.
bool kiss_cardwallet_active(void)
{
    return s_active && !s_new && s_applet == SC_APPLET_SATOCHIP;
}

bool kiss_cardwallet_seedcard(void)
{
    return s_active && !s_new && s_applet == SC_APPLET_SEEDKEEPER;
}

int kiss_cardwallet_seed_count(void)
{
    return kiss_cardwallet_seedcard() ? s_sk_n : 0;
}

const char *kiss_cardwallet_seed_label(int i)
{
    if (!kiss_cardwallet_seedcard() || i < 0 || i >= s_sk_n)
        return NULL;
    return s_sk[i].label;
}

int kiss_cardwallet_load_seed(int i, char *words, size_t cap)
{
    if (words && cap) words[0] = 0;
    if (!kiss_cardwallet_seedcard() || i < 0 || i >= s_sk_n || !words)
        return SC_ERR_ORDER;
    // The entry's own passphrase is not used: a passphrase on this signer
    // is typed at unlock and never stored.
    char pass[256];
    int rc = kiss_sk_load(&s_card, s_sk[i].id, words, cap, pass, sizeof pass);
    kiss_wipe(pass, sizeof pass);
    if (rc != SC_OK)
        kiss_wipe(words, cap);
    return rc;
}

bool kiss_cardwallet_needs_2fa(void)
{
    return s_connected && s_card.needs_2fa;
}

bool kiss_cardwallet_diy(void)
{
    return s_active && s_card.diy;
}

bool kiss_cardwallet_is_new(void)
{
    return s_active && s_new;
}

int kiss_cardwallet_remember(void)
{
    if (!s_active || !s_new || !s_card.genuine)
        return -1;
    if (known_set(s_card.authentikey) != 0)
        return -1;
    memcpy(s_known, s_card.authentikey, 65);
    s_new = false;
    return 0;
}

int kiss_cardwallet_forget_card(void)
{
    int a = known_set_as(SC_APPLET_SATOCHIP, NULL);
    int b = known_set_as(SC_APPLET_SEEDKEEPER, NULL);
    return a == 0 && b == 0 ? 0 : -1;
}

int kiss_cardwallet_fingerprint(uint8_t out[4])
{
    if (!kiss_cardwallet_active() || !out)
        return 1;
    memcpy(out, s_fp, 4);
    return 0;
}

const struct ext_key *kiss_cardwallet_account(uint32_t purpose, bool testnet)
{
    int p = purpose_index(purpose);
    if (!kiss_cardwallet_active() || p < 0 || !s_acct_ok[p][testnet ? 1 : 0])
        return NULL;
    return &s_acct[p][testnet ? 1 : 0];
}

int kiss_cardwallet_sign(const uint32_t *path, int depth, const uint8_t hash32[32],
                         uint8_t *der, size_t *der_len)
{
    *der_len = 0;
    if (!kiss_cardwallet_active())
        return SC_ERR_ORDER;
    return kiss_satochip_sign(&s_card, path, depth, hash32, der, der_len);
}
