// Desktop tests for main/kiss_seed.c (step 7: user-owned seed).
// Runs FIRST in kisstest: it ends with the dev mnemonic stored, which the
// rest of the suite (addresses, PSBTs) relies on once kiss_session_open
// reads the stored seed instead of a compiled-in constant.
#include <stdio.h>
#include <string.h>

#include "kiss_backup.h"
#include "kiss_cardwallet.h"
#include "kiss_crypto.h"
#include "kiss_duress.h"
#include "kiss_gword.h"
#include "kiss_cards_q.h"
#include "kiss_seed.h"
#include "kiss_lookalike.h"

#define DEV_WORDS "abandon abandon abandon abandon abandon abandon " \
                  "abandon abandon abandon abandon abandon about"
// another well-known BIP39 test-vector mnemonic (entropy 0x80..0 pattern)
#define ALT_WORDS "legal winner thank year wave sausage worth useful legal " \
                  "winner thank yellow"

static int sfails;

// mnemonic -> numeric SeedQR digits, built from a real mnemonic so the tests
// prove a WELL-FORMED one is read, not only that junk is refused. Returns the
// digit count, or 0 if a word is not on the list.
static size_t seed_digits(const char *mnemonic, char *out, size_t out_len)
{
    size_t d = 0;
    const char *p = mnemonic;
    while (*p && d + 4 < out_len) {
        char w[12]; size_t n = 0;
        while (*p && *p != ' ' && n + 1 < sizeof w) w[n++] = *p++;
        w[n] = 0;
        if (*p == ' ') p++;
        int idx = -1;
        for (int i = 0; i < 2048; i++) {
            const char *c = NULL;
            if (kiss_seed_word(i, &c) == 0 && strcmp(c, w) == 0) { idx = i; break; }
        }
        if (idx < 0) return 0;
        d += (size_t)snprintf(out + d, out_len - d, "%04d", idx);
    }
    return d;
}

static void schk(const char *name, int ok) {
    if (ok) printf("PASS: %s\n", name);
    else { printf("FAIL: %s\n", name); sfails++; }
}

int test_seed_layer(void) {
    char words[WSEED_MAX_MNEMONIC];
    uint8_t ent[32];

    // ---- entropy -> words (BIP39 published vectors) ----
    memset(ent, 0x00, sizeof ent);
    schk("entropy16(0x00) -> words rc",
         kiss_seed_from_entropy(ent, 16, words, sizeof words) == 0);
    schk("entropy16(0x00) -> abandon..about", strcmp(words, DEV_WORDS) == 0);
    schk("12-word result validates", kiss_seed_validate(words) == 0);

    memset(ent, 0xFF, sizeof ent);
    schk("entropy32(0xFF) -> words rc",
         kiss_seed_from_entropy(ent, 32, words, sizeof words) == 0);
    {
        int spaces = 0;
        for (const char *p = words; *p; p++) if (*p == ' ') spaces++;
        schk("entropy32 gives 24 words", spaces == 23);
    }
    schk("24-word result validates", kiss_seed_validate(words) == 0);
    schk("entropy of 20 bytes refused",
         kiss_seed_from_entropy(ent, 20, words, sizeof words) != 0);

    // ---- validation catches damage ----
    schk("valid dev words validate", kiss_seed_validate(DEV_WORDS) == 0);
    schk("checksum damage caught", kiss_seed_validate(
        "abandon abandon abandon abandon abandon abandon "
        "abandon abandon abandon abandon abandon abandon") != 0);
    schk("non-wordlist word caught", kiss_seed_validate(
        "abandon abandon abandon abandon abandon abandon "
        "abandon abandon abandon abandon abandon fruitninja") != 0);
    schk("empty refused", kiss_seed_validate("") != 0);

    // ---- store / load / wipe ----
    schk("wipe (clean slate) ok", kiss_seed_wipe() == 0);
    schk("no seed after wipe", kiss_seed_exists() == 0);
    schk("load with none stored refuses", kiss_seed_load(words, sizeof words) != 0);
    schk("store rejects bad checksum", kiss_seed_store(
        "abandon abandon abandon abandon abandon abandon "
        "abandon abandon abandon abandon abandon abandon") != 0);
    schk("still no seed", kiss_seed_exists() == 0);
    schk("store alt words ok", kiss_seed_store(ALT_WORDS) == 0);
    schk("seed exists now", kiss_seed_exists() == 1);
    schk("load rc", kiss_seed_load(words, sizeof words) == 0);
    schk("load roundtrips", strcmp(words, ALT_WORDS) == 0);

    // ---- the session must follow the STORED seed ----
    uint8_t fp[4] = {0};
    schk("fingerprint(alt seed) rc", kiss_fingerprint("", fp) == 0);
    int alt_is_dev = (fp[0] == 0x73 && fp[1] == 0xC5 && fp[2] == 0xDA && fp[3] == 0x0A);
    schk("alt seed is NOT the dev fingerprint", !alt_is_dev);

    schk("store dev words ok", kiss_seed_store(DEV_WORDS) == 0);
    schk("fingerprint(dev seed) rc", kiss_fingerprint("", fp) == 0);
    schk("dev fingerprint 73C5DA0A",
         fp[0] == 0x73 && fp[1] == 0xC5 && fp[2] == 0xDA && fp[3] == 0x0A);

    schk("session opens from stored seed", kiss_session_open("") == 0);
    kiss_set_network(0);          // the dev vector is a mainnet address
    char addr[92];
    schk("address from stored seed rc", kiss_session_address(0, 0, addr, sizeof addr) == 0);
    schk("address matches dev vector",
         strcmp(addr, "bc1qcr8te4kr609gcawutmrza0j4xv80jy8z306fyu") == 0);
    kiss_session_close();

    // wiped device refuses to open a session at all, and has forgotten the
    // Satochip card it remembered, as the device's partition erase does
    extern int test_satocard_remember_card(void);
    schk("wipe: a remembered card first",
         test_satocard_remember_card() == 0 && kiss_cardwallet_test_remembered());
    schk("wipe ok", kiss_seed_wipe() == 0);
    schk("wipe: the remembered card went with it", !kiss_cardwallet_test_remembered());
    schk("open refused with no seed", kiss_session_open("") != 0);
    schk("fingerprint refused with no seed", kiss_fingerprint("", fp) != 0);

    // ---- wordlist access for the wizard ----
    {
        const char *w = NULL;
        schk("word(0) rc", kiss_seed_word(0, &w) == 0);
        schk("word(0) = abandon", w && strcmp(w, "abandon") == 0);
        schk("word(2047) rc", kiss_seed_word(2047, &w) == 0);
        schk("word(2047) = zoo", w && strcmp(w, "zoo") == 0);
        schk("word(2048) refused", kiss_seed_word(2048, &w) != 0);
        const char *sug[3];
        int n = kiss_seed_suggest("aban", sug, 3);
        schk("suggest(aban) finds abandon", n >= 1 && strcmp(sug[0], "abandon") == 0);
        n = kiss_seed_suggest("zo", sug, 3);
        schk("suggest(zo) finds zone first", n >= 2 && strcmp(sug[0], "zone") == 0);
        schk("suggest(zo) keeps early match intact", strcmp(sug[1], "zoo") == 0);
        schk("suggest(qqq) empty", kiss_seed_suggest("qqq", sug, 3) == 0);
    }

    // ---- pen slips: one seed word written as its look alike twin ----
    // Cases from the "legal winner" BIP39 test vector. "dinner" for "winner"
    // breaks the checksum, and the only twin that mends it is "winner" back.
    {
        kiss_slip_t sl[8];
        const char *w = NULL;
        int n = kiss_seed_slips("legal dinner thank year wave sausage worth "
                                "useful legal winner thank yellow", sl, 8);
        schk("slips: dinner for winner has one repair", n == 1);
        schk("slips: it is word #2 back to winner",
             n >= 1 && sl[0].pos == 1 && kiss_seed_word(sl[0].word, &w) == 0
             && w && strcmp(w, "winner") == 0);
        // "wage" for "wave" keeps the checksum: four one-twin repairs, in
        // word order, the true one last.
        n = kiss_seed_slips("legal winner thank year wage sausage worth "
                            "useful legal winner thank yellow", sl, 2);
        schk("slips: wage for wave counts all four past max", n == 4);
        schk("slips: first two in word order, inner then wear",
             sl[0].pos == 1 && kiss_seed_word(sl[0].word, &w) == 0
             && !strcmp(w, "inner") && sl[1].pos == 3
             && kiss_seed_word(sl[1].word, &w) == 0 && !strcmp(w, "wear"));
        n = kiss_seed_slips("legal winner thank year wage sausage worth "
                            "useful legal winner thank yellow", sl, 8);
        schk("slips: the true word is among them",
             n == 4 && sl[3].pos == 4 && kiss_seed_word(sl[3].word, &w) == 0
             && !strcmp(w, "wave"));
        // Paged from an offset: the fourth alone, and the count still all.
        n = kiss_seed_slips_from("legal winner thank year wage sausage worth "
                                 "useful legal winner thank yellow", 3, sl, 3);
        schk("slips from 3: the fourth is wave, the count is all four",
             n == 4 && sl[0].pos == 4 && kiss_seed_word(sl[0].word, &w) == 0
             && !strcmp(w, "wave"));
        // Pages split evenly, at most three each, and cover every repair
        // once: four are two and two, never three and one alone.
        {
            int ok = 1;
            for (int t = 0; t <= 40 && ok; t++) {
                const int pages = kiss_slip_pages(t);
                int next = 0;
                for (int p = 0; p < pages; p++) {
                    const int c = kiss_slip_on_page(t, p);
                    if (kiss_slip_skip(t, p) != next || c > KISS_SLIP_PAGE
                        || (t > KISS_SLIP_PAGE && c < 2) || (t > 0 && c < 1))
                        ok = 0;
                    next += c;
                }
                if (next != t || kiss_slip_on_page(t, pages) != 0) ok = 0;
            }
            schk("slip pages: even, at most three, every repair once", ok);
            schk("slip pages: four are two and two",
                 kiss_slip_pages(4) == 2 && kiss_slip_on_page(4, 0) == 2
                 && kiss_slip_on_page(4, 1) == 2 && kiss_slip_skip(4, 1) == 2);
            schk("slip pages: seven are three, two and two",
                 kiss_slip_on_page(7, 0) == 3 && kiss_slip_on_page(7, 1) == 2
                 && kiss_slip_on_page(7, 2) == 2 && kiss_slip_skip(7, 2) == 5);
        }
        // btcrecover's spelled alike test, held to Python's difflib over the
        // whole list: SequenceMatcher(None, x, w).ratio() >= 0.65 holds for
        // 17,655 pairs of different words, at most 36 for one w, every twin
        // among them.
        {
            int all = 0, most = 0, twin_out = 0;
            for (int i = 0; i < 2048; i++) {
                const char *w = kiss_lastword_word((uint16_t)i);
                int c = 0;
                for (int k = 0; k < 2048; k++) {
                    const char *x = kiss_lastword_word((uint16_t)k);
                    const bool close = kiss_spelled_alike(w, x);
                    c += close;
                    if (kiss_lookalike(w, x) && !close) twin_out++;
                }
                all += c;
                if (c > most) most = c;
            }
            schk("spelled alike: as many pairs as difflib", all == 17655);
            schk("spelled alike: the most for one word fits the search",
                 most == 36 && most <= KISS_CLOSE_MAX);
            schk("spelled alike: every twin is spelled alike", twin_out == 0);
            // x first, as difflib orders them: one way passes, the other not.
            schk("spelled alike: the typed word is difflib's second sequence",
                 kiss_spelled_alike("zztide", "zzdiet") && !kiss_spelled_alike("zzdiet", "zztide"));
            schk("spelled alike: usage for sausage, not itself",
                 kiss_spelled_alike("usage", "sausage") && !kiss_spelled_alike("usage", "usage")
                 && !kiss_spelled_alike("usage", "zoo"));
        }
        // One wrong seed word, found by the code under the seed words.
        {
            static const char *orig = "legal winner thank year wave sausage "
                                      "worth useful legal winner thank yellow";
            char got[WSEED_MAX_MNEMONIC];
            uint8_t fp[4], bad[4];
            kiss_fpsearch_t fs;
            schk("find: the code of the true seed words",
                 kiss_seed_words_fp(orig, fp) == 0);
            // "music" is no twin of "worth": found in the last pass.
            int ok = kiss_fpsearch_init(&fs, "legal winner thank year wave sausage "
                                        "music useful legal winner thank yellow", fp) == 0;
            while (ok && !kiss_fpsearch_step(&fs, 64)) {}
            schk("find: a wrong word that is no twin is found by the code",
                 ok && fs.found && fs.fix.kind == KISS_FIX_CHANGE && fs.fix.pos == 6
                 && kiss_fpsearch_words(&fs, got, sizeof got) == 0 && !strcmp(got, orig));
            schk("find: each try that reached a derivation passed the checksum",
                 fs.derived > 0 && fs.derived < fs.next);
            kiss_fpsearch_wipe(&fs);
            ok = kiss_fpsearch_init(&fs, "legal winner thank year sausage wave "
                                    "worth useful legal winner thank yellow", fp) == 0;
            while (ok && !kiss_fpsearch_step(&fs, 64)) {}
            schk("find: two swapped seed words are found",
                 ok && fs.found && fs.fix.kind == KISS_FIX_SWAP && fs.fix.pos == 4
                 && kiss_fpsearch_words(&fs, got, sizeof got) == 0 && !strcmp(got, orig));
            kiss_fpsearch_wipe(&fs);
            memcpy(bad, fp, 4);
            bad[3] ^= 1;
            ok = kiss_fpsearch_init(&fs, "legal winner thank year wave sausage "
                                    "music useful legal winner thank yellow", bad) == 0;
            while (ok && !kiss_fpsearch_step(&fs, 64)) {}
            schk("find: a code no fix gives is not found, after every try",
                 ok && fs.done && !fs.found && !fs.failed && fs.next == fs.total
                 && kiss_fpsearch_words(&fs, got, sizeof got) != 0);
            schk("find: about one try in 16 reaches a derivation on 12 words",
                 fs.derived > 1600 && fs.derived < 2400);
            kiss_fpsearch_wipe(&fs);
            // Two small mistakes, as btcrecover's first pass finds them.
            ok = kiss_fpsearch_init(&fs, "legal winner thank year wave usage "
                                    "worth useful legal winter thank yellow", fp) == 0;
            while (ok && !kiss_fpsearch_step(&fs, 64)) {}
            schk("find: two misspelled seed words are found together",
                 ok && fs.found && fs.nfix == 2
                 && fs.fix.kind == KISS_FIX_CHANGE && fs.fix.pos == 5
                 && fs.fix2.kind == KISS_FIX_CHANGE && fs.fix2.pos == 9
                 && kiss_fpsearch_words(&fs, got, sizeof got) == 0 && !strcmp(got, orig));
            schk("find: two mistakes come before the any word pass",
                 fs.next <= fs.small_at + fs.small_n);
            kiss_fpsearch_wipe(&fs);
            ok = kiss_fpsearch_init(&fs, "legal winner thank year sausage wave "
                                    "worth useful legal winner tank yellow", fp) == 0;
            while (ok && !kiss_fpsearch_step(&fs, 64)) {}
            schk("find: a swap and a misspelled seed word are found together",
                 ok && fs.found && fs.nfix == 2
                 && fs.fix.kind == KISS_FIX_SWAP && fs.fix.pos == 4
                 && fs.fix2.kind == KISS_FIX_CHANGE && fs.fix2.pos == 10
                 && kiss_fpsearch_words(&fs, got, sizeof got) == 0 && !strcmp(got, orig));
            kiss_fpsearch_wipe(&fs);
            // One spelled alike word that is no one letter twin: found alone in
            // the small mistakes, before the any word pass.
            ok = kiss_fpsearch_init(&fs, "legal winner thank year wave usage "
                                    "worth useful legal winner thank yellow", fp) == 0;
            while (ok && !kiss_fpsearch_step(&fs, 64)) {}
            schk("find: one spelled alike word is found in the small mistakes",
                 ok && fs.found && fs.nfix == 1 && fs.fix.pos == 5
                 && fs.next > fs.small_at && fs.next <= fs.small_at + fs.small_n
                 && kiss_fpsearch_words(&fs, got, sizeof got) == 0 && !strcmp(got, orig));
            kiss_fpsearch_wipe(&fs);
            static const char *o24 = "legal winner thank year wave sausage worth "
                "useful legal winner thank year wave sausage worth useful legal "
                "winner thank year wave sausage worth title";
            schk("find: the code of 24 seed words", kiss_seed_words_fp(o24, fp) == 0);
            ok = kiss_fpsearch_init(&fs, "legal winner thank year wave sausage worth "
                "useful legal winner thank year wave sausage worth useful legal "
                "winner thank year wave sausage north title", fp) == 0;
            while (ok && !kiss_fpsearch_step(&fs, 64)) {}
            schk("find: a twin slip on 24 seed words is found",
                 ok && fs.found && fs.fix.kind == KISS_FIX_CHANGE && fs.fix.pos == 22
                 && kiss_fpsearch_words(&fs, got, sizeof got) == 0 && !strcmp(got, o24));
            kiss_fpsearch_wipe(&fs);
            // Two swaps, at the first and the last neighbours of 24.
            ok = kiss_fpsearch_init(&fs, "winner legal thank year wave sausage worth "
                "useful legal winner thank year wave sausage worth useful legal "
                "winner thank year wave sausage title worth", fp) == 0;
            while (ok && !kiss_fpsearch_step(&fs, 64)) {}
            schk("find: two swaps on 24 seed words, the last neighbours included",
                 ok && fs.found && fs.nfix == 2
                 && fs.fix.kind == KISS_FIX_SWAP && fs.fix.pos == 0
                 && fs.fix2.kind == KISS_FIX_SWAP && fs.fix2.pos == 22
                 && kiss_fpsearch_words(&fs, got, sizeof got) == 0 && !strcmp(got, o24));
            kiss_fpsearch_wipe(&fs);
            // Seed words that already give the code are never their own fix.
            ok = kiss_fpsearch_init(&fs, o24, fp) == 0;
            while (ok && !kiss_fpsearch_step(&fs, 64)) {}
            schk("find: the typed seed words are not offered as a fix",
                 ok && fs.done && !fs.found && !fs.failed && fs.next == fs.total);
            kiss_fpsearch_wipe(&fs);
            schk("find: 11 seed words refused",
                 kiss_fpsearch_init(&fs, "legal winner thank year wave sausage "
                                    "worth useful legal winner thank", fp) == -1);
            schk("find: a word off the list refused",
                 kiss_fpsearch_init(&fs, "legal winner thank year wave sausage "
                                    "wurth useful legal winner thank yellow", fp) == -1);
            schk("find: a refused start leaves nothing behind",
                 fs.n == 0 && fs.idx[0] == 0 && fs.idx[5] == 0);
            {
                static const kiss_fpsearch_t zero;
                memset(&fs, 0xA5, sizeof fs);
                const bool no_words = kiss_fpsearch_init(&fs, NULL, fp) == -1
                                      && !memcmp(&fs, &zero, sizeof fs);
                memset(&fs, 0xA5, sizeof fs);
                const bool no_fp = kiss_fpsearch_init(&fs, orig, NULL) == -1
                                   && !memcmp(&fs, &zero, sizeof fs);
                schk("find: a start with no seed words wipes the whole state", no_words);
                schk("find: a start with no fingerprint wipes the whole state", no_fp);
            }
            kiss_fpsearch_wipe(&fs);
            // The typed seed words, judged before any search.
            schk("find: the true code again", kiss_seed_words_fp(orig, fp) == 0);
            memcpy(bad, fp, 4);
            bad[3] ^= 1;
            schk("find: typed seed words that give the fingerprint match",
                 kiss_fpsearch_typed(orig, fp) == 1);
            schk("find: typed seed words with extra spaces still match",
                 kiss_fpsearch_typed("  legal winner thank year wave  sausage worth "
                                     "useful legal winner thank yellow ", fp) == 1);
            schk("find: typed seed words with another fingerprint do not",
                 kiss_fpsearch_typed(orig, bad) == 0);
            schk("find: typed seed words failing the checksum are searched",
                 kiss_fpsearch_typed("legal winner thank year wave sausage "
                                     "music useful legal winner thank yellow", fp) == 0);
            schk("find: typed seed words off the list are not judged",
                 kiss_fpsearch_typed("legal winner thank year wave sausage "
                                     "wurth useful legal winner thank yellow", fp) == -1);
        }
        schk("slips from: a negative skip refused",
             kiss_seed_slips_from(DEV_WORDS, -1, sl, 1) == -1);
        schk("slips: NULL refused", kiss_seed_slips(NULL, sl, 1) == -1);
        schk("slips: off list word refused",
             kiss_seed_slips("legal zzzz thank year wave sausage worth useful "
                             "legal winner thank yellow", sl, 1) == -1);
        schk("slips: 11 words refused",
             kiss_seed_slips("legal winner thank year wave sausage worth "
                             "useful legal winner thank", sl, 1) == -1);
        schk("slips: 13 words refused",
             kiss_seed_slips("legal winner thank year wave sausage worth "
                             "useful legal winner thank yellow yellow", sl, 1) == -1);
        schk("slips: an overlong last word refused",
             kiss_seed_slips("legal winner thank year wave sausage worth "
                             "useful legal winner thank yellowyellow", sl, 1) == -1);
        // Spaces between words are not a word: the same one repair.
        n = kiss_seed_slips("  legal  dinner thank year wave sausage worth "
                            "useful legal winner thank yellow  ", sl, 8);
        schk("slips: extra spaces give the same repair",
             n == 1 && sl[0].pos == 1 && kiss_seed_word(sl[0].word, &w) == 0
             && !strcmp(w, "winner"));
        // 24 words, the 8 bit checksum: "wage" for the second "wave" breaks
        // it, and word #13 back to wave is among the repairs.
        n = kiss_seed_slips("legal winner thank year wave sausage worth useful "
                            "legal winner thank year wage sausage worth useful "
                            "legal winner thank year wave sausage worth title",
                            sl, 8);
        {
            bool back = false;
            for (int i = 0; i < n && i < 8; i++)
                back |= sl[i].pos == 12 && kiss_seed_word(sl[i].word, &w) == 0
                        && !strcmp(w, "wave");
            schk("slips: 24 words, word #13 back to wave is offered", n >= 1 && back);
        }
        // The code a slip's words give, so the owner can match the paper:
        // the "abandon ... about" vector's is the well known 73C5DA0A.
        uint8_t f1[4] = {0}, f2[4] = {0};
        schk("words fp: abandon about is 73C5DA0A",
             kiss_seed_words_fp(DEV_WORDS, f1) == 0 && f1[0] == 0x73
             && f1[1] == 0xC5 && f1[2] == 0xDA && f1[3] == 0x0A);
        schk("words fp: a slip gives a different code",
             kiss_seed_words_fp("legal winner thank year wage sausage worth "
                                "useful legal winner thank yellow", f1) == 0
             && kiss_seed_words_fp(ALT_WORDS, f2) == 0 && memcmp(f1, f2, 4) != 0);
        schk("words fp: invalid words refused",
             kiss_seed_words_fp("legal dinner thank year wave sausage worth "
                                "useful legal winner thank yellow", f1) != 0);
    }

    // backup verification: word-by-word compare, first-mismatch index
    schk("diff: identical -> -1", kiss_seed_diff_word(DEV_WORDS, DEV_WORDS) == -1);
    schk("diff: leading/trailing spaces ignored",
         kiss_seed_diff_word("  " DEV_WORDS " ", DEV_WORDS) == -1);
    schk("diff: last word wrong -> 11",
         kiss_seed_diff_word(
             "abandon abandon abandon abandon abandon abandon "
             "abandon abandon abandon abandon abandon abandon", DEV_WORDS) == 11);
    schk("diff: first word wrong -> 0",
         kiss_seed_diff_word("ability winner thank year wave sausage worth "
                               "useful legal winner thank yellow", ALT_WORDS) == 0);
    schk("diff: word #3 wrong -> 2",
         kiss_seed_diff_word("legal winner THANK year wave sausage worth "
                               "useful legal winner thank yellow", ALT_WORDS) == 2);
    schk("diff: prefix-of-word is a mismatch (aban vs abandon)",
         kiss_seed_diff_word("aban", "abandon") == 0);
    schk("diff: fewer words -> mismatch at the short end",
         kiss_seed_diff_word("legal winner", ALT_WORDS) == 2);
    schk("diff: extra words -> mismatch at the extra one",
         kiss_seed_diff_word(ALT_WORDS " extra", ALT_WORDS) == 12);

    // ---- QR seed import (amnesic mode: load the seed, sign, power off) ----
    // KISS never EXPORTS a seed as a QR. It reads one a user already made
    // elsewhere (SeedSigner / Krux), which is the whole point of amnesic mode.
    {
        char got[WSEED_MAX_MNEMONIC];

        // The famous vectors are all refused now, so every ACCEPT test needs a
        // mnemonic with real entropy behind it. Built here rather than pasted
        // so it cannot quietly become another published one.
        char good12[WSEED_MAX_MNEMONIC], good24[WSEED_MAX_MNEMONIC];
        for (size_t i = 0; i < sizeof ent; i++) ent[i] = (uint8_t)(i * 37 + 11);
        kiss_seed_from_entropy(ent, 16, good12, sizeof good12);
        kiss_seed_from_entropy(ent, 32, good24, sizeof good24);

        // 1. a text mnemonic, which Krux can seal instead of the entropy
        schk("plaintext: plain mnemonic rc",
             kiss_seed_from_plaintext(good12, strlen(good12), got, sizeof got) == 0);
        schk("plaintext: plain mnemonic roundtrips", strcmp(got, good12) == 0);
        {
            char padded[WSEED_MAX_MNEMONIC + 8];
            snprintf(padded, sizeof padded, "  %s\n", good12);
            schk("plaintext: plain mnemonic with stray spaces",
                 kiss_seed_from_plaintext(padded, strlen(padded), got, sizeof got) == 0
                 && strcmp(got, good12) == 0);
        }
        schk("plaintext: plain mnemonic with a bad checksum refused",
             kiss_seed_from_plaintext(
                 "abandon abandon abandon abandon abandon abandon "
                 "abandon abandon abandon abandon abandon abandon", 71,
                 got, sizeof got) != 0);
        // The canonical zero-entropy vector is ACCEPTED now, in every build:
        // every PSBT fixture this repo emits is derived from it, so a signer
        // that cannot hold it cannot verify one of them on hardware, and the
        // sign flow is the one flow no simulator can prove. It is still a
        // wallet the whole world can spend from, which is exactly what a test
        // wallet on testnet is for. kiss_seed.c carries the reasoning.
        schk("plaintext: the abandon vector is taken",
             kiss_seed_from_plaintext(DEV_WORDS, strlen(DEV_WORDS), got, sizeof got) == 0);
        schk("plaintext: the 0x80 vector refused as text",
             kiss_seed_from_plaintext(ALT_WORDS, strlen(ALT_WORDS), got, sizeof got) != 0);

        // 2. digits are not an envelope's plaintext. A SeedQR off the camera
        // is not read at all any more; an opened backup
        // holds entropy bytes or words, never the digit form.
        {
            char d12[49], d24[97];
            schk("plaintext: built 48 digits for 12 words",
                 seed_digits(good12, d12, sizeof d12) == 48);
            schk("plaintext: built 96 digits for 24 words",
                 seed_digits(good24, d24, sizeof d24) == 96);
            schk("plaintext: a valid 48 digit SeedQR is refused",
                 kiss_seed_from_plaintext(d12, 48, got, sizeof got) != 0);
            schk("plaintext: a valid 96 digit SeedQR is refused",
                 kiss_seed_from_plaintext(d24, 96, got, sizeof got) != 0);
            schk("plaintext: a refused SeedQR leaves nothing behind",
                 got[0] == 0);
        }
        // abandon = 0000 (x11), about = 0003: the vector every BIP39 page
        // prints, refused twice over now.
        schk("plaintext: the abandon vector as digits is refused",
             kiss_seed_from_plaintext(
                 "000000000000000000000000000000000000000000000003", 48,
                 got, sizeof got) != 0);

        // 3. raw entropy bytes, 16 or 32: what Krux seals, and what this
        // signer seals
        // Ordinary entropy still goes straight through, and must agree with the
        // entropy path byte for byte.
        for (size_t i = 0; i < sizeof ent; i++) ent[i] = (uint8_t)(i * 37 + 11);
        kiss_seed_from_entropy(ent, 16, words, sizeof words);
        schk("plaintext: 16 bytes rc",
             kiss_seed_from_plaintext((const char *)ent, 16, got, sizeof got) == 0);
        schk("plaintext: 16 matches entropy path", strcmp(got, words) == 0);
        kiss_seed_from_entropy(ent, 32, words, sizeof words);
        schk("plaintext: 32 rc",
             kiss_seed_from_plaintext((const char *)ent, 32, got, sizeof got) == 0);
        schk("plaintext: 32 matches entropy path", strcmp(got, words) == 0);
        schk("plaintext: 20 raw bytes refused",
             kiss_seed_from_plaintext((const char *)ent, 20, got, sizeof got) != 0);

        // Degenerate entropy is refused on the way out of the envelope too.
        // kiss_seed_from_entropy is NOT the gate -- it happily turns 32 zero
        // bytes into the dev mnemonic -- so the check lives here and these
        // prove it.
        memset(ent, 0x00, sizeof ent);
        // 16 zero BYTES encode to the abandon vector exactly -- they are one
        // seed, not two -- so this follows it through the carve-out. 32 zero
        // bytes are a different mnemonic and stay refused, which is what keeps
        // the hole one seed wide rather than "zeros are fine".
        schk("plaintext: all-zero 16 is the abandon vector, taken",
             kiss_seed_from_plaintext((const char *)ent, 16, got, sizeof got) == 0);
        schk("plaintext: all-zero 32 refused",
             kiss_seed_from_plaintext((const char *)ent, 32, got, sizeof got) != 0);
        memset(ent, 0xFF, sizeof ent);
        schk("plaintext: all-ones 32 refused",
             kiss_seed_from_plaintext((const char *)ent, 32, got, sizeof got) != 0);
        memset(ent, 0xA5, sizeof ent);   // one repeated byte, half the bits set
        schk("plaintext: one repeated byte refused",
             kiss_seed_from_plaintext((const char *)ent, 32, got, sizeof got) != 0);
        // ... and a single bit set in 32 bytes: not all one value, still nothing
        memset(ent, 0x00, sizeof ent); ent[7] = 0x08;
        schk("plaintext: near-empty entropy refused",
             kiss_seed_from_plaintext((const char *)ent, 32, got, sizeof got) != 0);

        schk("plaintext: empty refused", kiss_seed_from_plaintext("", 0, got, sizeof got) != 0);
        schk("plaintext: garbage refused",
             kiss_seed_from_plaintext("hello world", 11, got, sizeof got) != 0);
        // a NUL-terminated buffer must not leak the old value on failure
        got[0] = 'x';
        kiss_seed_from_plaintext("hello world", 11, got, sizeof got);
        schk("plaintext: output cleared on failure", got[0] == 0);

        // ---- the gate itself, straight ----
        // Two arms: degenerate BYTES, and a word sequence the blind draw's
        // judge blocks. The abandon vector is the one that needs both -- its
        // entropy is all-zero, and its INDICES are ten zeros and a three, which
        // is what the word arm sees once the checksum word is excluded.
        schk("degen: the abandon vector is allowed through",
             kiss_seed_degenerate(DEV_WORDS) == 0);
        schk("degen: the 0x80 vector", kiss_seed_degenerate(ALT_WORDS) == 1);
        schk("degen: real entropy passes", kiss_seed_degenerate(good12) == 0);
        schk("degen: real 24 word entropy passes", kiss_seed_degenerate(good24) == 0);
        memset(ent, 0xAA, sizeof ent);
        kiss_seed_from_entropy(ent, 16, words, sizeof words);
        schk("degen: one repeated byte", kiss_seed_degenerate(words) == 1);
        schk("degen: empty is not this function's question",
             kiss_seed_degenerate("") == 0 && kiss_seed_degenerate(NULL) == 0);
        schk("degen: not a mnemonic is not this function's question",
             kiss_seed_degenerate("hello world") == 0);
        // The checked form tells "not judged" apart, so a path taking words
        // never reads a failed decode as clean.
        schk("degen checked: not a mnemonic is not judged",
             kiss_seed_degenerate_checked("hello world") == -1
             && kiss_seed_degenerate_checked("") == -1
             && kiss_seed_degenerate_checked(NULL) == -1);
        schk("degen checked: judged answers match",
             kiss_seed_degenerate_checked(ALT_WORDS) == 1
             && kiss_seed_degenerate_checked(good12) == 0
             && kiss_seed_degenerate_checked(DEV_WORDS) == 0);
        // Every BIP39 length is judged, not only 12 and 24; 27 words decode
        // in the vendored libwally but no signer makes them: not judged, so
        // an encrypted backup holding them is refused, never taken unjudged.
        {
            static const char *w15 = "frozen protect account local hawk pencil "
                "rescue grid swallow receive spin device notice father salon";
            static const char *w18 = "web mind puzzle material infant kitchen "
                "vehicle guilt annual hope route boring lawn bottom tone forest "
                "object direct";
            static const char *w21 = "lake potato obey update small brother "
                "object stone spin grant palace gun omit remain meadow memory "
                "please camp romance since service";
            static const char *w27 = "truck tuition property agree there fiber "
                "final alert life hybrid album merit orient okay zero capable "
                "potato dial income easy slim light blur tag diary culture fossil";
            char out27[WSEED_MAX_MNEMONIC];
            schk("degen checked: 15, 18 and 21 words are judged",
                 kiss_seed_degenerate_checked(w15) == 0
                 && kiss_seed_degenerate_checked(w18) == 0
                 && kiss_seed_degenerate_checked(w21) == 0);
            schk("degen checked: 27 words are not judged",
                 kiss_seed_degenerate_checked(w27) == -1);
            schk("plaintext: 27 seed words refused",
                 kiss_seed_from_plaintext(w27, strlen(w27), out27, sizeof out27) != 0);
        }

        // The two facts ABOUT a seed die with it. They are not settings and
        // are deliberately absent from KEEP_KEYS, so a wipe takes them -- and
        // the host has to reach the same state the device's partition erase
        // reaches for free, or the simulator answers "how were these keys
        // made?" about a wallet that was erased.
        kiss_seed_set_entropy_note(WSEED_ENTQ_CARDS | WC_Q_DUP);
        kiss_seed_set_source(WSEED_SRC_DICE);
        schk("wipe: the note and the source are readable first",
             kiss_seed_entropy_note() != 0 && kiss_seed_source() == WSEED_SRC_DICE);
        schk("wipe: rc", kiss_seed_wipe() == WSEED_OK);
        schk("wipe: the entropy note went with the seed",
             kiss_seed_entropy_note() == 0);
        schk("wipe: the source went with the seed",
             kiss_seed_source() == WSEED_SRC_NONE);
        schk("wipe: and the seed really is gone",
             kiss_seed_load(words, sizeof words) != 0);

        // The gate refuses to TAKE a seed. It must never refuse to OPEN one:
        // the storage read back paths run kiss_seed_validate, and a device that
        // already holds the abandon vector has to keep unlocking. The rest of
        // this suite depends on exactly that -- it stores DEV_WORDS below and
        // derives addresses from it -- so this states it rather than leaving it
        // as a side effect nobody would notice breaking.
        schk("degen: a degenerate seed still validates",
             kiss_seed_validate(DEV_WORDS) == 0);
        schk("degen: and still stores and loads", kiss_seed_store(DEV_WORDS) == 0);
        {
            char back[WSEED_MAX_MNEMONIC];
            schk("degen: load returns it unchanged",
                 kiss_seed_load(back, sizeof back) == 0 &&
                 strcmp(back, DEV_WORDS) == 0);
        }
    }

    // ---- storage mode: amnesic never touches persistent storage ----
    {
        char got[WSEED_MAX_MNEMONIC];
        char exact[sizeof ALT_WORDS];
        char short_out[sizeof ALT_WORDS - 1];

        schk("mode defaults to KEEP", kiss_seed_mode() == WSEED_MODE_KEEP);
        schk("wipe before mode tests", kiss_seed_wipe() == 0);

        schk("set AMNESIC succeeds",
             kiss_seed_set_mode(WSEED_MODE_AMNESIC) == 0);
        schk("mode reads back AMNESIC", kiss_seed_mode() == WSEED_MODE_AMNESIC);
        schk("amnesic: stage ok", kiss_seed_stage(ALT_WORDS) == 0);
        memset(short_out, 0xA5, sizeof short_out);
        schk("pending: too-small load refused and cleared",
             kiss_seed_load(short_out, sizeof short_out) == WSEED_ERR_INVALID &&
             short_out[0] == '\0');
        schk("pending: exact-size load succeeds",
             kiss_seed_load(exact, sizeof exact) == WSEED_OK &&
             strcmp(exact, ALT_WORDS) == 0);
        schk("amnesic: commit ok", kiss_seed_commit() == 0);
        // the session must work for as long as the device stays unlocked...
        schk("amnesic: seed visible while unlocked", kiss_seed_exists() == 1);
        memset(short_out, 0xA5, sizeof short_out);
        schk("amnesic: too-small load refused and cleared",
             kiss_seed_load(short_out, sizeof short_out) == WSEED_ERR_INVALID &&
             short_out[0] == '\0');
        schk("amnesic: load rc", kiss_seed_load(got, sizeof got) == 0);
        schk("amnesic: load roundtrips", strcmp(got, ALT_WORDS) == 0);
        schk("amnesic: session opens", kiss_session_open("") == 0);
        kiss_session_close();
        // ...and kiss_session_close is the lock: RAM is the ONLY copy, so
        // the seed has to be gone with it
        schk("amnesic: seed gone after lock", kiss_seed_exists() == 0);
        schk("amnesic: load refused after lock",
             kiss_seed_load(got, sizeof got) != 0);
        // nothing must have reached persistent storage at any point
        schk("set KEEP succeeds", kiss_seed_set_mode(WSEED_MODE_KEEP) == 0);
        schk("amnesic: nothing was persisted", kiss_seed_exists() == 0);

        // KEEP still survives a lock, which is the whole difference
        schk("keep: stage ok", kiss_seed_stage(ALT_WORDS) == 0);
        schk("keep: commit ok", kiss_seed_commit() == 0);
        schk("keep: session opens", kiss_session_open("") == 0);
        kiss_session_close();
        schk("keep: seed survives lock", kiss_seed_exists() == 1);
        schk("keep: load roundtrips",
             kiss_seed_load(got, sizeof got) == 0 && strcmp(got, ALT_WORDS) == 0);

        // switching to amnesic must not leave the old seed behind
        schk("switch to AMNESIC succeeds",
             kiss_seed_set_mode(WSEED_MODE_AMNESIC) == 0);
        schk("switching to amnesic wipes stored seed", kiss_seed_exists() == 0);
        schk("switch back to KEEP succeeds",
             kiss_seed_set_mode(WSEED_MODE_KEEP) == 0);
    }

    // ---- setup wizard: nothing reaches flash before commit ----
    // The wizard's FIRST screen asks KEEP vs NOTHING SAVED, long before any
    // new words exist. Applying that choice on the tap erased the wallet the
    // user still had: one BACK tap, or a power cut, and it was gone with
    // nothing to replace it. The choice is staged like the mnemonic is, and
    // kiss_seed_commit is the single moment flash changes.
    {
        char got[WSEED_MAX_MNEMONIC];

        schk("wizard: set KEEP succeeds",
             kiss_seed_set_mode(WSEED_MODE_KEEP) == 0);
        schk("wizard: a wallet is stored to begin with",
             kiss_seed_store(DEV_WORDS) == 0);

        kiss_seed_stage_mode(WSEED_MODE_AMNESIC);
        schk("wizard: staged mode reads back AMNESIC",
             kiss_seed_mode() == WSEED_MODE_AMNESIC);
        schk("wizard: picking NOTHING SAVED does not erase yet",
             kiss_seed_load(got, sizeof got) == 0 &&
             strcmp(got, DEV_WORDS) == 0);

        kiss_seed_discard();            // BACK, cancel, or a lost session
        schk("wizard: backing out restores the stored mode",
             kiss_seed_mode() == WSEED_MODE_KEEP);
        schk("wizard: backing out leaves the old wallet intact",
             kiss_seed_load(got, sizeof got) == 0 &&
             strcmp(got, DEV_WORDS) == 0);

        // finishing the ritual is what actually applies it
        kiss_seed_stage_mode(WSEED_MODE_AMNESIC);
        schk("wizard: stage the new words", kiss_seed_stage(ALT_WORDS) == 0);
        schk("wizard: commit ok", kiss_seed_commit() == 0);
        schk("wizard: commit applied the amnesic mode",
             kiss_seed_mode() == WSEED_MODE_AMNESIC);
        kiss_seed_forget();             // the amnesic lock drops the RAM copy
        schk("wizard: commit took the old wallet with it",
             kiss_seed_exists() == 0);

        // the same guarantee in the other direction: a KEEP wizard that is
        // abandoned must not overwrite the wallet already on the device
        schk("wizard: restore KEEP mode succeeds",
             kiss_seed_set_mode(WSEED_MODE_KEEP) == 0);
        schk("wizard: restore a stored wallet", kiss_seed_store(DEV_WORDS) == 0);
        schk("wizard: stage a replacement", kiss_seed_stage(ALT_WORDS) == 0);
        kiss_seed_discard();
        schk("wizard: abandoned replacement leaves the old words",
             kiss_seed_load(got, sizeof got) == 0 &&
             strcmp(got, DEV_WORDS) == 0);

        // START A NEW WALLET, KEEP -> KEEP: the transition that now runs a
        // residue scrub after the write, because nvs_set_str only overwrites
        // the replaced mnemonic logically and it stayed readable on its page.
        //
        // The host has no log-structured store, so these assert the CONTRACT
        // the scrub must not break -- right words, mode still KEEP, wallet
        // still there. Whether the old bytes are physically gone is a device
        // fact and only a chip dump can answer it.
        schk("replace: stage a KEEP replacement", kiss_seed_stage(ALT_WORDS) == 0);
        schk("replace: commit ok", kiss_seed_commit() == 0);
        schk("replace: mode is still KEEP", kiss_seed_mode() == WSEED_MODE_KEEP);
        schk("replace: a wallet still exists", kiss_seed_exists() == 1);
        schk("replace: the new words are what loads",
             kiss_seed_load(got, sizeof got) == 0 &&
             strcmp(got, ALT_WORDS) == 0);
        schk("replace: nothing is left staged", kiss_seed_commit() != 0);

        // and it survives being done twice in a row, which is the shape of an
        // owner who changes their mind at the wizard
        schk("replace: stage a second replacement", kiss_seed_stage(DEV_WORDS) == 0);
        schk("replace: second commit ok", kiss_seed_commit() == 0);
        schk("replace: second replacement loads",
             kiss_seed_load(got, sizeof got) == 0 &&
             strcmp(got, DEV_WORDS) == 0);

        // the paper check was a claim about the wallet that just went away
        {
            uint8_t fp[4] = { 0x11, 0x22, 0x33, 0x44 };
            kiss_backup_mark(fp);
            schk("replace: paper marked before the replacement",
                 kiss_backup_checked(fp));
            schk("replace: stage over a checked wallet",
                 kiss_seed_stage(ALT_WORDS) == 0);
            schk("replace: commit ok", kiss_seed_commit() == 0);
            schk("replace: the paper check did not survive",
                 !kiss_backup_checked(fp));
        }

        // and neither did the word that opened the wallet that went away.
        // kiss_seed_commit forgets it on every commit of new words; on device
        // the scrub's partition erase takes "gwown" as well.
        {
            gw_template_t t;
            memset(&t, 0, sizeof t);
            t.strokes = 2;
            t.set = 1;
            schk("replace: word set before the replacement",
                 gw_stored_set(&t) == 0 && gw_stored_any());
            schk("replace: stage over a wallet with a word",
                 kiss_seed_stage(DEV_WORDS) == 0);
            schk("replace: commit ok", kiss_seed_commit() == 0);
            schk("replace: the word did not survive", !gw_stored_any());
        }

        // FIRST setup is not a replacement, and must not be treated as one.
        // storage_mode_read calls a factory-fresh store KEEP, so a scrub gated
        // on the mode alone would erase the partition on the way IN -- taking
        // the accent and language the owner had just picked, and opening a
        // power-cut window on a device whose only wallet is the one being
        // written. There has to be a wallet there already for there to be
        // residue.
        {
            uint8_t fp[4] = { 0x55, 0x66, 0x77, 0x88 };
            schk("first setup: wipe to factory", kiss_seed_wipe() == 0);
            schk("first setup: no wallet", kiss_seed_exists() == 0);
            kiss_backup_mark(fp);      // stands in for any pre-setup NVS state
            // and a word written during setup, which is the same question
            // asked of the thing the replacement branch DOES scrub
            gw_template_t t;
            memset(&t, 0, sizeof t);
            t.strokes = 2;
            t.set = 1;
            schk("first setup: write a word on the way in",
                 gw_stored_set(&t) == 0);
            schk("first setup: stage the first wallet",
                 kiss_seed_stage(DEV_WORDS) == 0);
            schk("first setup: commit ok", kiss_seed_commit() == 0);
            schk("first setup: the wallet is there",
                 kiss_seed_load(got, sizeof got) == 0 &&
                 strcmp(got, DEV_WORDS) == 0);
            schk("first setup: nothing was scrubbed on the way in",
                 kiss_backup_checked(fp));
            // A word belongs to the words it was written for, so even the first
            // commit forgets one. Setup writes the owner's word after the
            // commit, and no stand-in is written before there are seed words,
            // so on a real device there is none here to lose.
            schk("first setup: a word from before the words is forgotten",
                 !gw_stored_any());
            kiss_duress_forget();
            kiss_backup_forget();
        }
    }

    // ---- AMNESIC to KEEP: new words forget the old way in ----
    // The AMNESIC branch erases nothing on the way out, so without the one
    // forget in kiss_seed_commit a word or YubiKey record from before stayed.
    {
        char got[WSEED_MAX_MNEMONIC];
        gw_template_t t;
        memset(&t, 0, sizeof t);
        t.strokes = 2;
        t.set = 1;
        schk("amnesic->keep: start AMNESIC",
             kiss_seed_set_mode(WSEED_MODE_AMNESIC) == 0 &&
             kiss_seed_stage(DEV_WORDS) == 0 && kiss_seed_commit() == 0);
        schk("amnesic->keep: a word stored",
             gw_stored_set(&t) == 0 && gw_stored_any());
        kiss_seed_stage_mode(WSEED_MODE_KEEP);
        schk("amnesic->keep: commit new words",
             kiss_seed_stage(ALT_WORDS) == 0 && kiss_seed_commit() == 0 &&
             kiss_seed_load(got, sizeof got) == 0 && strcmp(got, ALT_WORDS) == 0);
        schk("amnesic->keep: the word is gone", !gw_stored_any());
        (void)kiss_duress_forget();
    }

    // ---- a forget that fails at commit is owed, once ----
    // The new wallet is saved either way, so the commit says CLEANUP. Setup
    // retries the forget once, before its word step, and never after: a later
    // retry would erase the word written for the new wallet. The debt is also
    // written to flash, for a power cut before setup gets there.
    {
        gw_template_t t;
        memset(&t, 0, sizeof t);
        t.strokes = 2;
        t.set = 1;
        schk("forget owed: a word with nothing owed",
             gw_stored_set(&t) == 0 && gw_stored_any());
        schk("forget owed: nothing owed leaves the word alone",
             kiss_seed_forget_owed() == 0 && gw_stored_any());
        kiss_seed_stage_mode(WSEED_MODE_KEEP);
        schk("forget owed: stage new words", kiss_seed_stage(ALT_WORDS) == 0);
        gw_test_fail_next_set();
        schk("forget owed: the commit reports the cleanup",
             kiss_seed_commit() == WSEED_ERR_CLEANUP);
        schk("forget owed: the old word survived the commit", gw_stored_any());
        kiss_seed_settle_owed();
        schk("forget owed: a session opening during setup leaves it to setup",
             gw_stored_any());
        gw_test_fail_next_set();
        schk("forget owed: a retry that fails says so",
             kiss_seed_forget_owed() != 0 && gw_stored_any());
        schk("forget owed: a failed retry still pays the debt",
             kiss_seed_forget_owed() == 0 && gw_stored_any());
        kiss_seed_test_reboot();
        kiss_seed_settle_owed();
        schk("forget owed: nor does a session after a power cut",
             gw_stored_any());

        // fails again: owed, then retried and cleared
        schk("forget owed: stage again", kiss_seed_stage(DEV_WORDS) == 0);
        gw_test_fail_next_set();
        schk("forget owed: second commit reports the cleanup",
             kiss_seed_commit() == WSEED_ERR_CLEANUP && gw_stored_any());
        schk("forget owed: the retry clears the old word",
             kiss_seed_forget_owed() == 0 && !gw_stored_any());
        schk("forget owed: the new word is written",
             gw_stored_set(&t) == 0 && gw_stored_any());
        schk("forget owed: a later call leaves the new word alone",
             kiss_seed_forget_owed() == 0 && gw_stored_any());
        kiss_seed_settle_owed();
        schk("forget owed: so does a later session", gw_stored_any());

        // a power cut before setup reached its retry: the next session
        // settles it, once
        schk("forget owed: stage a third time", kiss_seed_stage(ALT_WORDS) == 0);
        gw_test_fail_next_set();
        schk("forget owed: third commit reports the cleanup",
             kiss_seed_commit() == WSEED_ERR_CLEANUP && gw_stored_any());
        kiss_seed_test_reboot();
        kiss_seed_settle_owed();
        schk("forget owed: the first session after the power cut clears it",
             !gw_stored_any());
        schk("forget owed: a word written in that session",
             gw_stored_set(&t) == 0 && gw_stored_any());
        kiss_seed_settle_owed();
        schk("forget owed: survives the next session",
             gw_stored_any() && kiss_seed_forget_owed() == 0 && gw_stored_any());

        // a commit whose forget succeeds owes nothing
        schk("forget owed: stage a fourth time", kiss_seed_stage(DEV_WORDS) == 0);
        gw_test_fail_next_set();
        schk("forget owed: fourth commit owes it",
             kiss_seed_commit() == WSEED_ERR_CLEANUP);
        schk("forget owed: a clean commit clears what was owed",
             kiss_seed_stage(ALT_WORDS) == 0 && kiss_seed_commit() == 0 &&
             gw_stored_set(&t) == 0 && kiss_seed_forget_owed() == 0 &&
             gw_stored_any());
        kiss_seed_settle_owed();
        schk("forget owed: and leaves no debt in flash", gw_stored_any());
        (void)kiss_duress_forget();
    }

    // ---- a temporary wallet leaves the stored one exactly as it was ----
    // A seed card's words are loaded for one session. Opening, using, refusing
    // writes and locking must all end with the stored wallet, its mode and its
    // notes untouched, and nothing about the card wallet saved.
    {
        char got[WSEED_MAX_MNEMONIC];

        schk("temp: start from KEEP", kiss_seed_set_mode(WSEED_MODE_KEEP) == 0);
        schk("temp: a wallet is stored", kiss_seed_store(DEV_WORDS) == 0);
        kiss_seed_set_source(WSEED_SRC_DICE);
        kiss_seed_set_entropy_note(WSEED_ENTQ_CARDS | WC_Q_DUP);

        schk("temp: bad words refused", kiss_seed_open_temp("abandon") != 0);
        schk("temp: nothing opened by a refusal", !kiss_seed_temp_open());

        schk("temp: opens", kiss_seed_open_temp(ALT_WORDS) == WSEED_OK);
        schk("temp: reports open", kiss_seed_temp_open());
        schk("temp: reads as nothing saved",
             kiss_seed_mode() == WSEED_MODE_AMNESIC);
        schk("temp: exists", kiss_seed_exists() == 1);
        schk("temp: load returns the card words",
             kiss_seed_load(got, sizeof got) == 0 && strcmp(got, ALT_WORDS) == 0);

        // every way of writing or moving a wallet refuses while it is open
        schk("temp: set_mode AMNESIC refused (would erase the stored wallet)",
             kiss_seed_set_mode(WSEED_MODE_AMNESIC) != 0);
        schk("temp: set_mode KEEP refused",
             kiss_seed_set_mode(WSEED_MODE_KEEP) != 0);
        schk("temp: move_to SD refused", kiss_seed_move_to(WSEED_MODE_SD) != 0);
        schk("temp: move_to AMNESIC refused",
             kiss_seed_move_to(WSEED_MODE_AMNESIC) != 0);
        schk("temp: stage refused", kiss_seed_stage(ALT_WORDS) != 0);
        schk("temp: commit refused", kiss_seed_commit() != 0);
        schk("temp: store refused", kiss_seed_store(ALT_WORDS) != 0);

        schk("temp: session opens", kiss_session_open("") == 0);
        kiss_session_close();
        schk("temp: gone after lock", !kiss_seed_temp_open());
        schk("temp: stored mode is back", kiss_seed_mode() == WSEED_MODE_KEEP);
        schk("temp: stored wallet unchanged after lock",
             kiss_seed_load(got, sizeof got) == 0 && strcmp(got, DEV_WORDS) == 0);
        schk("temp: source note unchanged",
             kiss_seed_source() == WSEED_SRC_DICE);
        schk("temp: entropy note unchanged",
             kiss_seed_entropy_note() == (WSEED_ENTQ_CARDS | WC_Q_DUP));

        // setup owns the session while it has anything staged
        schk("temp: setup stages", kiss_seed_stage(ALT_WORDS) == 0);
        schk("temp: refused mid setup", kiss_seed_open_temp(ALT_WORDS) != 0);
        kiss_seed_discard();
        kiss_seed_stage_mode(WSEED_MODE_SD);
        schk("temp: refused with only a mode staged",
             kiss_seed_open_temp(ALT_WORDS) != 0);
        kiss_seed_discard();

        // a wipe takes the temporary wallet with everything else
        schk("temp: reopens", kiss_seed_open_temp(ALT_WORDS) == WSEED_OK);
        schk("temp: wipe rc", kiss_seed_wipe() == WSEED_OK);
        schk("temp: wipe closed it", !kiss_seed_temp_open() &&
             kiss_seed_exists() == 0);
    }

    // leave the dev seed stored: the rest of the suite depends on it
    schk("restore dev words for suite", kiss_seed_store(DEV_WORDS) == 0);
    return sfails;
}
