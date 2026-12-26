// QR codes shown to the camera, one after another, as text or as animated
// parts whose checksums are right.
//
// Input: [bit 0: the bytes are UR part contents][16 bit length][bytes]...
#include "bytewords.h"
#include "fuzz.h"
#include "qr_transport.h"

#define QR_TEXT_MAX 2953      // the most one QR code holds

static void feed_part(qrt_parser_t *q, const uint8_t *p, size_t n)
{
    static char line[9000];
    unsigned seq = p[0] | p[1] << 8, total = p[2] | p[3] << 8;
    char *words = NULL;
    if (!bytewords_encode(p + 4, n - 4, &words)) return;
    int len = seq ? snprintf(line, sizeof line, "ur:crypto-psbt/%u-%u/%s", seq, total, words)
                  : snprintf(line, sizeof line, "ur:crypto-psbt/%s", words);
    bytewords_free(words);
    if (len > 0 && len <= QR_TEXT_MAX) qrt_parser_feed(q, line, (size_t)len);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    fz_in in = { data, size };
    int parts = fz_u8(&in) & 1;
    qrt_parser_t *q = qrt_parser_new();
    if (!q) return 0;
    while (in.n >= 2) {
        size_t n = fz_u16(&in);
        if (n > in.n) n = in.n;
        if (n > QR_TEXT_MAX) n = QR_TEXT_MAX;
        if (!parts) {
            uint8_t *c = fz_copy(in.p, n);
            qrt_parser_feed(q, (const char *)c, n);
            free(c);
        } else if (n > 4) {
            feed_part(q, in.p, n);
        }
        in.p += n;
        in.n -= n;
        MUST(qrt_parser_seen(q) >= 0 && qrt_parser_total(q) >= 0, "negative progress");
        if (qrt_parser_complete(q)) {
            uint8_t *out = malloc(4096);
            size_t got = 0;
            if (qrt_parser_result(q, out, 4096, &got) == 0) MUST(got <= 4096, "result past the buffer");
            if (qrt_parser_result(q, out, 100, &got) == 0) MUST(got <= 100, "result past a small buffer");
            free(out);
        }
    }
    qrt_parser_free(q);
    return 0;
}
