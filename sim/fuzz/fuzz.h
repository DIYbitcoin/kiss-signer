// Shared by the fuzz targets in this folder. See sim/fuzz/README.md.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerInitialize(int *argc, char ***argv);

// A rule the signer must keep was broken. abort() is what makes the fuzzer
// keep the input that did it.
#define MUST(cond, what) \
    do { if (!(cond)) { fprintf(stderr, "BROKEN RULE: %s\n", (what)); abort(); } } while (0)

// The input, read from the front. Reads past the end give zeros, so a short
// input is still a complete one.
typedef struct { const uint8_t *p; size_t n; } fz_in;

static inline uint8_t fz_u8(fz_in *in)
{
    if (!in->n) return 0;
    in->n--;
    return *in->p++;
}

static inline uint16_t fz_u16(fz_in *in)
{
    uint8_t lo = fz_u8(in);
    return (uint16_t)(lo | fz_u8(in) << 8);
}

static inline size_t fz_take(fz_in *in, uint8_t *out, size_t want)
{
    if (want > in->n) want = in->n;
    if (want) memcpy(out, in->p, want);
    in->p += want;
    in->n -= want;
    return want;
}

// An exact size heap copy, so one byte read past the end is caught.
static inline uint8_t *fz_copy(const uint8_t *p, size_t n)
{
    uint8_t *c = malloc(n ? n : 1);
    MUST(c, "out of memory in the harness");
    if (n) memcpy(c, p, n);
    return c;
}
