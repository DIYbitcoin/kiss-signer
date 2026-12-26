// Text and firmware files: the coordinator's usage line, a message to sign,
// a firmware image's description and version, and its signature trailer.
//
// Input: [which][bytes]
#include "fuzz.h"
#include "kiss_fw.h"
#include "kiss_msgsign.h"
#include "kiss_pqsig.h"
#include "kiss_usage.h"

static size_t g_passed;
static int sink(const uint8_t *p, size_t n, void *u)
{
    static volatile uint8_t z;
    (void)u;
    for (size_t i = 0; i < n; i++) z ^= p[i];
    g_passed += n;
    return 0;
}

static void trailer(const uint8_t *x, size_t n)
{
    kiss_pqsig_stream_t *s = malloc(sizeof *s);
    size_t at = 0, step = 0, tail_len = 0;
    uint8_t digest[32];
    const uint8_t *tail = NULL;
    g_passed = 0;
    kiss_pqsig_stream_init(s);
    while (at < n) {                             // pieces of uneven size
        size_t l = 1 + x[(at * 7 + step++) % n] * 37u;
        if (l > n - at) l = n - at;
        kiss_pqsig_stream_feed(s, x + at, l, sink, NULL);
        at += l;
    }
    if (kiss_pqsig_stream_end(s, digest, &tail, &tail_len) == 0) {
        MUST(tail_len == KISS_PQSIG_TRAILER_LEN && g_passed + tail_len == n, "bytes lost before the trailer");
        // A true signature is allowed to pass. No signature fits two images.
        if (kiss_pqsig_check(digest, tail, tail_len) == KISS_PQSIG_OK) {
            digest[0] ^= 1;
            MUST(kiss_pqsig_check(digest, tail, tail_len) != KISS_PQSIG_OK,
                 "one signature passed for two firmware images");
        }
    }
    free(s);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 2) return 0;
    size_t n = size - 1;
    uint8_t *x = fz_copy(data + 1, n);
    switch (data[0] % 5) {
    case 0: {
        kiss_usage_msg_t u;
        memset(&u, 0xAA, sizeof u);
        if (kiss_usage_parse((const char *)x, n, &u) == 0) {
            MUST(memchr(u.addr, 0, sizeof u.addr), "address without an end");
            MUST(u.high >= -1 && u.high <= KISS_USAGE_MAX_INDEX, "address number out of range");
            MUST(u.script >= 0 && u.script <= 2, "script type out of range");
        }
        break;
    }
    case 1: {
        char ver[32], proj[32];
        uint32_t sv;
        if (kiss_fw_desc_parse(x, n, ver, sizeof ver, proj, sizeof proj) == 0)
            MUST(memchr(ver, 0, sizeof ver) && memchr(proj, 0, sizeof proj), "name without an end");
        kiss_fw_desc_secure_version(x, n, &sv);
        break;
    }
    case 2: {
        char a[40] = { 0 }, b[40] = { 0 };
        size_t half = n / 2 < 39 ? n / 2 : 39;
        memcpy(a, x, half);
        memcpy(b, x + n / 2, half);
        int ab = kiss_fw_version_cmp(a, b), ba = kiss_fw_version_cmp(b, a);
        MUST((ab > 0) == (ba < 0) && (ab < 0) == (ba > 0), "two versions each newer than the other");
        break;
    }
    case 3: trailer(x, n); break;
    case 4: {
        kiss_msg_req_t r;
        if (kiss_msg_parse((const char *)x, n, &r) == KISS_MSG_OK)
            MUST(r.msg >= (const char *)x && r.msg + r.msg_len <= (const char *)x + n,
                 "the message lies outside the request");
        break;
    }
    }
    free(x);
    return 0;
}
