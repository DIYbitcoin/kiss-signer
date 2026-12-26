// Encrypted backups and sealed seeds from an SD card or a QR code, and the
// plaintext an opened backup turns into words.
//
// Input: [which][bytes]
#include "fuzz.h"
#include "kiss_kef.h"
#include "kiss_seed.h"
#include "kiss_seed_sd.h"

static void envelope(const uint8_t *x, size_t n)
{
    kef_env_t e;
    int known = kef_parse(x, n, &e) == 0;
    if (known) {
        MUST(e.id >= x && e.id + e.id_len <= x + n, "the ID lies outside the file");
        MUST(e.payload >= x && e.payload + e.payload_len <= x + n, "the payload lies outside the file");
    }
    int sniffed = kef_sniff(x, n);
    if (sniffed) {
        MUST(known, "claimed as a backup, but it does not parse");
        MUST(n != 16 && n != 32, "claimed seed entropy as a backup");
        // The version byte is under 0x20, and the words or the numbers of a
        // seed QR hold no byte that is.
        int low = 0;
        for (size_t i = 0; i < n; i++) low |= x[i] < 0x20;
        MUST(low, "claimed plain text as a backup");
    }
    if (kef_is_passphrase(x, n)) MUST(known, "a passphrase backup that does not parse");
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 2) return 0;
    size_t n = size - 1;
    uint8_t *x = fz_copy(data + 1, n);
    char words[256];
    switch (data[0] % 4) {
    case 0: envelope(x, n); break;
    case 1: {
        uint8_t raw[KEF_MAX_ENV];
        size_t got = 0;
        if (kef_unarmor(x, n, raw, sizeof raw, &got) == 0) {
            MUST(got <= sizeof raw && kef_sniff(raw, got), "unarmored into something else");
            envelope(raw, got);
        }
        break;
    }
    case 2:
        if (kiss_seed_from_plaintext((const char *)x, n, words, sizeof words) == 0)
            MUST(kiss_seed_validate(words) == 0, "words that do not check out");
        else
            MUST(!words[0], "words left behind after a refusal");
        break;
    case 3: {
        // The key is known here, so an input may be a true seal under it.
        static const uint8_t KEY[32] = { 7 };
        memset(words, 'x', sizeof words);
        if (sd_seed_open(KEY, x, n, words, sizeof words) == 0)
            MUST(memchr(words, 0, sizeof words), "opened words without an end");
        else
            for (size_t i = 0; i < sizeof words; i++)
                MUST(!words[i], "bytes left behind after a refusal");
        break;
    }
    }
    free(x);
    return 0;
}
