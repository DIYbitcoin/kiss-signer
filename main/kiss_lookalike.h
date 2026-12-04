// Two BIP39 words one pen slip apart: one letter changed, added or dropped,
// or two neighbouring letters swapped (angle/ankle, trip/tip, act/cat).
//
// A slip like that on the backup paper is the one the checksum misses: the
// paper still holds list words, and a single wrong word passes the BIP39
// checksum 1 time in 16 on 12 words, restoring other keys with no error.
// 753 of the 2048 English words have such a twin, about 4 in every 12 seed
// words. The backup quiz asks those words and offers their twins as the
// wrong answers, so a slip shows up while the owner is still copying.
//
// No twin pair shares its first 4 letters (the list is built that way), so
// every twin is a different word at entry too. sim/test_lastword.c holds the
// whole list to these sets.
//
// Header only: the walk's simulator stubs the wordlist module, and these two
// work against whichever list kiss_lastword_word serves.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "kiss_lastword.h"

static inline bool kiss_lookalike(const char *a, const char *b)
{
    if (!a || !b) return false;
    size_t la = strlen(a), lb = strlen(b);
    if (la == lb) {
        size_t i = 0;
        while (i < la && a[i] == b[i]) i++;
        if (i == la) return false;                       // the same word
        if (!strcmp(a + i + 1, b + i + 1)) return true;  // one letter changed
        return i + 1 < la && a[i] == b[i + 1] && a[i + 1] == b[i]
               && !strcmp(a + i + 2, b + i + 2);         // neighbours swapped
    }
    if (la + 1 == lb || lb + 1 == la) {                  // one letter added
        const char *s = la < lb ? a : b, *l = la < lb ? b : a;
        size_t i = 0;
        while (s[i] && s[i] == l[i]) i++;
        return !strcmp(s + i, l + i + 1);
    }
    return false;
}

// Every list word one slip from w, the first max of them into out[] (stable
// pointers into the list), in list order. Returns how many there are in all,
// so max 0 with out NULL only asks whether w has a twin. "wine" has the most,
// 8. The simulator's stand in list repeats its 24 words, none of them a twin
// of another, so there it always answers 0.
static inline int kiss_lookalike_twins(const char *w, const char *out[], int max)
{
    int n = 0;
    for (int i = 0; i < 2048; i++) {
        const char *c = kiss_lastword_word((uint16_t)i);
        if (!c || !kiss_lookalike(w, c)) continue;
        if (out && n < max) out[n] = c;
        n++;
    }
    return n;
}
