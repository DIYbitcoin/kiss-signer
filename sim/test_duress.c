// Desktop tests for main/kiss_duress.c -- which signer a drawing opens.
//
// The failure that matters most is the one in front of an attacker: the owner
// draws KISS under pressure and anything other than the decoy opens. So KISS
// is checked first and in every state the device can be in, and every assert
// is shown to fail when the line it guards is broken.
#include <stdio.h>
#include <string.h>

#include "kiss_duress.h"
#include "kiss_gword.h"

static int dfails;

static void dchk(const char *name, int ok) {
    if (ok) printf("PASS: %s\n", name);
    else { printf("FAIL: %s\n", name); dfails++; }
}

static void fixed_rng(uint8_t *out, size_t n)
{
    static uint8_t c = 0x10;
    for (size_t i = 0; i < n; i++) out[i] = c++;
}

static const char *XPUB_REAL =
    "xpub661MyMwAqRbcFtXgS5sYJABqqG9YLmC4Q1Rdap9gSE8NqtwybGhePY2gZ29ESFjqJoCu1Rupje8YtGqsefD265TMg7usUDFdp6W1EGMcet8";
static const char *XPUB_SPARE =
    "xpub661MyMwAqRbcEYS8w7XLSVeEsBXy79zSzH1J8vCdxAZningWLdN3zgtU6LBpB85b3D2yc8sfvZU521AAwdZafEz7mnzBBsz4wKY5e4cp9LB";

// ---- the judgment, with no YubiKey ----------------------------------------
static void test_judge(void)
{
    kiss_duress_forget();
    kiss_duress_key_seen(false);
    dchk("judge: KISS opens the decoy", kiss_duress_judge(false, true) == WDR_DECOY);
    dchk("judge: the word opens the passphrase", kiss_duress_judge(true, false) == WDR_REAL);
    dchk("judge: a drawing that is both opens the decoy",
         kiss_duress_judge(true, true) == WDR_DECOY);
    dchk("judge: anything else opens nothing", kiss_duress_judge(false, false) == WDR_NONE);
}

// ---- the YubiKey -----------------------------------------------------------
//
// The failure that matters: a real signer reachable WITHOUT the YubiKey when
// the owner asked for one, and KISS reaching it WITH one.
static void test_duress_key(void)
{
    kiss_duress_forget();
    uint8_t cred[64], hsalt[32];
    for (int i = 0; i < 64; i++) cred[i] = (uint8_t)(0x30 + i);
    for (int i = 0; i < 32; i++) hsalt[i] = (uint8_t)(0x70 + i);
    uint8_t ans[32], wrong[32];
    for (int i = 0; i < 32; i++) { ans[i] = (uint8_t)(0xA0 + i); wrong[i] = ans[i]; }
    wrong[31] ^= 1;
    kiss_duress_key_t rec;


    dchk("key: off by default", kiss_duress_key_mode() == WDK_OFF);
    dchk("key: no record by default", kiss_duress_key_get(NULL) != 0);
    dchk("key: make a record",
         kiss_duress_key_make(&rec, cred, sizeof cred, hsalt, ans, XPUB_REAL, fixed_rng) == 0);
    {
        const uint8_t *p = (const uint8_t *)&rec;
        int found = 0;
        for (size_t i = 0; i + 32 <= sizeof rec; i++)
            if (memcmp(p + i, ans, 32) == 0) found = 1;
        dchk("key: the record keeps no answer in the clear", !found);
    }
    dchk("key: the right answer matches", kiss_duress_key_answer_ok(&rec, ans));
    dchk("key: one bit off does not", !kiss_duress_key_answer_ok(&rec, wrong));
    dchk("key: the real xpub matches", kiss_duress_key_xpub_ok(&rec, XPUB_REAL));
    dchk("key: the spare's xpub does not", !kiss_duress_key_xpub_ok(&rec, XPUB_SPARE));
    dchk("key: a credential too short is refused",
         kiss_duress_key_make(&rec, cred, WDK_CRED_MIN - 1, hsalt, ans, XPUB_REAL, fixed_rng) != 0);
    dchk("key: a credential too long is refused",
         kiss_duress_key_make(&rec, cred, WDK_CRED_MAX + 1, hsalt, ans, XPUB_REAL, fixed_rng) != 0);
    dchk("key: the record keeps the credential and its salt",
         rec.cred_len == sizeof cred && memcmp(rec.cred, cred, sizeof cred) == 0 &&
         memcmp(rec.hsalt, hsalt, sizeof hsalt) == 0);
    dchk("key: on with no record is refused", kiss_duress_key_set(WDK_ON, NULL) != 0);
    dchk("key: an unknown mode is refused", kiss_duress_key_set(1, &rec) != 0 &&
                                           kiss_duress_key_set(3, &rec) != 0);
    kiss_duress_key_make(&rec, cred, sizeof cred, hsalt, ans, XPUB_REAL, fixed_rng);

    dchk("key: set", kiss_duress_key_set(WDK_ON, &rec) == 0 &&
                     kiss_duress_key_mode() == WDK_ON);
    kiss_duress_key_seen(false);
    dchk("key: the word without the YubiKey opens the decoy",
         kiss_duress_judge(true, false) == WDR_DECOY);
    dchk("key: KISS without the YubiKey opens the decoy",
         kiss_duress_judge(false, true) == WDR_DECOY);
    kiss_duress_key_seen(true);
    dchk("key: the word with the YubiKey opens the passphrase",
         kiss_duress_judge(true, false) == WDR_REAL);
    dchk("key: KISS with the YubiKey still opens the decoy",
         kiss_duress_judge(false, true) == WDR_DECOY);
    dchk("key: both with the YubiKey opens the decoy",
         kiss_duress_judge(true, true) == WDR_DECOY);
    dchk("key: anything else with the YubiKey opens nothing",
         kiss_duress_judge(false, false) == WDR_NONE);

    // Writing a new word does not clear the YubiKey.
    {
        gw_template_t t;
        memset(&t, 0, sizeof t);
        for (int i = 0; i < GW_PTS; i++) { t.x[i] = (int8_t)(i * 6 - 90); t.y[i] = (int8_t)(i % 7); }
        t.strokes = 2;
        t.set = 1;
        (void)gw_stored_set(&t);
        kiss_duress_key_seen(false);
        dchk("key: a new word still needs the YubiKey",
             kiss_duress_key_mode() == WDK_ON &&
             kiss_duress_judge(true, false) == WDR_DECOY);
    }

    // A record that will not read fails closed.
    kiss_duress_key_sim_damage();
    kiss_duress_key_seen(false);
    dchk("key: a damaged record still asks for the YubiKey",
         kiss_duress_key_mode() == WDK_ON &&
         kiss_duress_judge(true, false) == WDR_DECOY);

    // Off again, and a wipe takes it and the word.
    dchk("key: turning it off", kiss_duress_key_set(WDK_OFF, NULL) == 0 &&
                                kiss_duress_key_mode() == WDK_OFF);
    kiss_duress_key_seen(false);
    dchk("key: off again, the word needs nothing more",
         kiss_duress_judge(true, false) == WDR_REAL);
    kiss_duress_key_set(WDK_ON, &rec);
    kiss_duress_key_seen(true);
    kiss_duress_forget();
    dchk("key: a wipe forgets the YubiKey",
         kiss_duress_key_mode() == WDK_OFF && !kiss_duress_key_present());
    dchk("key: a wipe forgets the word", !gw_stored_any());
}

int test_duress(void)
{
    dfails = 0;
    test_judge();
    test_duress_key();
    return dfails;
}
