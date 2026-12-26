// A PSBT from a coordinator: load it, and where the signer would let the
// owner sign, sign it and hold the result against what the review showed.
//
// Input: [script type, bits 0-1; test network, bit 2][PSBT bytes]
#include <wally_core.h>
#include <wally_map.h>
#include <wally_psbt.h>
#include <wally_psbt_members.h>
#include <wally_transaction.h>

#include "fuzz.h"
#include "kiss_crypto.h"
#include "kiss_psbt.h"
#include "kiss_seed.h"

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    (void)argc; (void)argv;
    // The public test seed every PSBT fixture in this repo is made for.
    kiss_seed_store("abandon abandon abandon abandon abandon abandon "
                    "abandon abandon abandon abandon abandon about");
    MUST(kiss_session_open(NULL) == 0, "the test seed did not open");
    return 0;
}

static void refuses_everything(const char *sign, const char *share)
{
    static uint8_t out[24576];
    size_t n = 0;
    MUST(kiss_psbt_sign(out, sizeof out, &n) != 0, sign);
    MUST(kiss_psbt_share(out, sizeof out, &n) != 0, share);
}

static void check_review(const wpsbt_summary_t *s)
{
    uint64_t change = 0, send = 0;
    MUST(s->n_out <= WPSBT_MAX_OUTS, "more outputs than the review can show");
    for (uint32_t i = 0; i < s->n_out; i++) {
        MUST(memchr(s->outs[i].addr, 0, sizeof s->outs[i].addr), "address without an end");
        if (s->outs[i].is_change) change += s->outs[i].sats;
        else send += s->outs[i].sats;
    }
    MUST(change == s->change_sats && send == s->send_sats, "rows do not add up to the totals");
    MUST(s->in_sats == s->send_sats + s->change_sats + s->fee_sats, "in is not out plus fee");
}

static void check_signed(const wpsbt_summary_t *s, const wpsbt_details_t *d,
                         const uint8_t *out, size_t n)
{
    struct wally_psbt *p = NULL;
    // The signer reads a PSBT strictly and then loosely, so its own may need
    // the second. The fingerprint reads strictly, and may refuse that one.
    int strict = wally_psbt_from_bytes(out, n, 0, &p) == WALLY_OK;
    MUST(strict || wally_psbt_from_bytes(out, n, WALLY_PSBT_PARSE_FLAG_LOOSE, &p) == WALLY_OK,
         "the signed file does not parse");
    const struct wally_tx *tx = p->version == 0 ? p->tx : NULL;
    MUST(p->num_inputs == s->n_in && p->num_outputs == s->n_out, "signed counts differ from the review");
    for (size_t i = 0; i < p->num_outputs; i++)
        MUST((tx ? tx->outputs[i].satoshi : p->outputs[i].amount) == s->outs[i].sats,
             "a signed amount differs from the review");
    MUST(!tx || tx->locktime == s->locktime, "the signed locktime differs from the review");
    // Past WPSBT_MAX_INS inputs nothing is another signer's.
    for (size_t i = 0; i < p->num_inputs; i++)
        MUST((i < d->n_in && d->ins[i].foreign) || p->inputs[i].signatures.num_items ||
             wally_map_get_integer(&p->inputs[i].psbt_fields, 0x13),          // TAP_KEY_SIG
             "signed, with an input of ours left bare");
    wally_psbt_free(p);

    static uint8_t small[24576];
    size_t small_n = 0;
    char fp[9], small_fp[9];
    if (kiss_psbt_sig_fingerprint(out, n, fp) != 0) {
        MUST(!strict, "no fingerprint for a file that parses and holds signatures");
        return;
    }
    if (kiss_psbt_export_copy(out, n, small, sizeof small, &small_n) == 0) {
        MUST(small_n <= n, "the export copy grew");
        MUST(kiss_psbt_sig_fingerprint(small, small_n, small_fp) == 0 && !strcmp(fp, small_fp),
             "the export copy lost a signature");
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static wpsbt_summary_t s;
    static wpsbt_details_t details;
    static uint8_t out[24576];
    size_t n = 0;
    if (size < 1) return 0;
    kiss_set_script(data[0] & 3);
    kiss_set_network(data[0] >> 2 & 1);

    if (kiss_psbt_load(data + 1, size - 1, &s) != 0) {
        refuses_everything("signed after a failed load", "shared after a failed load");
        kiss_psbt_free();
        return 0;
    }
    int has_details = kiss_psbt_details(&details) == 0;
    if (s.status == WPSBT_STOP) {
        MUST(!has_details, "details on a STOP");
        refuses_everything("signed a STOP", "shared a STOP");
        kiss_psbt_free();
        return 0;
    }
    check_review(&s);
    if (s.share_only) {
        MUST(kiss_psbt_sign(out, sizeof out, &n) != 0, "signed a pass that only shares");
        kiss_psbt_share(out, sizeof out, &n);
        kiss_psbt_free();
        return 0;
    }
    int rc = kiss_psbt_sign(out, sizeof out, &n);
    kiss_psbt_free();
    if (rc == 0) {
        MUST(n <= sizeof out, "wrote past the buffer");
        MUST(has_details, "signed with no details page to show");
        check_signed(&s, &details, out, n);
    }
    return 0;
}

#ifndef KISS_FUZZ_REPLAY
// Plain byte edits nearly always break a PSBT's lengths, and the parser stops
// there. Two times in three, edit whole records instead: drop one, repeat one,
// or change its key or value and write the true lengths back.
size_t LLVMFuzzerMutate(uint8_t *data, size_t size, size_t max);
size_t LLVMFuzzerCustomMutator(uint8_t *data, size_t size, size_t max, unsigned seed);

typedef struct { size_t at, len, key, key_len, val, val_len; } record;

static uint32_t rnd(uint32_t *s, uint32_t n)
{
    *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5;
    return n ? *s % n : 0;
}

static int read_len(const uint8_t *b, size_t n, size_t *at, size_t *out)
{
    if (*at >= n) return 0;
    uint8_t c = b[(*at)++];
    if (c < 253) { *out = c; return 1; }
    if (c != 253 || n - *at < 2) return 0;       // longer than any input here
    *out = b[*at] | (size_t)b[*at + 1] << 8;
    *at += 2;
    return 1;
}

static size_t write_len(uint8_t *o, size_t v)
{
    if (v < 253) { o[0] = (uint8_t)v; return 1; }
    o[0] = 253; o[1] = (uint8_t)v; o[2] = (uint8_t)(v >> 8);
    return 3;
}

static int find_records(const uint8_t *b, size_t n, record *r, int max)
{
    size_t at = 6;                               // control byte and magic
    int c = 0;
    while (at < n && c < max) {
        record x = { .at = at };
        if (!read_len(b, n, &at, &x.key_len)) break;
        if (!x.key_len) continue;                // the end of a map
        if (x.key_len > n - at) break;
        x.key = at;
        at += x.key_len;
        if (!read_len(b, n, &at, &x.val_len) || x.val_len > n - at) break;
        x.val = at;
        at += x.val_len;
        x.len = at - x.at;
        r[c++] = x;
    }
    return c;
}

size_t LLVMFuzzerCustomMutator(uint8_t *data, size_t size, size_t max, unsigned seed)
{
    static record r[512];
    static uint8_t key[1 << 16], val[1 << 16], rec[1 << 18], old[1 << 16];
    uint32_t s = seed | 1;
    int c = size > sizeof old || rnd(&s, 3) == 0 ? 0 : find_records(data, size, r, 512);
    if (!c) return LLVMFuzzerMutate(data, size, max);

    record e = r[rnd(&s, (uint32_t)c)];
    size_t tail = e.at + e.len, n = 0;
    uint32_t op = rnd(&s, 6);
    if (op == 0) {                               // drop it
        memmove(data + e.at, data + tail, size - tail);
        return size - e.len;
    }
    if (op == 1) {                               // repeat it somewhere else
        size_t to = r[rnd(&s, (uint32_t)c)].at;
        if (size + e.len > max) return size;
        memcpy(rec, data + e.at, e.len);
        memmove(data + to + e.len, data + to, size - to);
        memcpy(data + to, rec, e.len);
        return size + e.len;
    }
    memcpy(key, data + e.key, e.key_len);
    memcpy(val, data + e.val, e.val_len);
    if (op == 2) key[0] = (uint8_t)rnd(&s, rnd(&s, 2) ? 0x24 : 256);
    else if (op == 3) e.key_len = LLVMFuzzerMutate(key, e.key_len, e.key_len + 40);
    else e.val_len = LLVMFuzzerMutate(val, e.val_len, e.val_len + 64);
    if (!e.key_len) { key[0] = 0; e.key_len = 1; }
    n = write_len(rec, e.key_len);
    memcpy(rec + n, key, e.key_len); n += e.key_len;
    n += write_len(rec + n, e.val_len);
    memcpy(rec + n, val, e.val_len); n += e.val_len;
    if (e.at + n + (size - tail) > max) return size;
    memcpy(old, data + tail, size - tail);
    memcpy(data + e.at, rec, n);
    memcpy(data + e.at + n, old, size - tail);
    return e.at + n + (size - tail);
}
#endif
