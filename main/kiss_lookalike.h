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

// ---- spelled alike: the wider test btcrecover's seed search uses ----
// The cutoff test inside Python's difflib.get_close_matches(typed, wordlist,
// n, 0.65), which btcrecover runs to find a seed word written as another
// spelled like it: SequenceMatcher(None, x, typed).ratio() >= 0.65, x first.
// Unlike get_close_matches this never ranks or cuts to a top few, and never
// answers the typed word itself. The ratio is twice the
// letters in matching blocks over both lengths; the blocks are difflib's, the
// longest match first (earliest in x, then earliest in typed), then the same
// on each side of it. No junk: difflib only junks in strings of 200 or more.
// About 8 or 9 list words for each word, against under 1 for the twins above.
static inline int kiss_spelled_blocks(const char *a, int alo, int ahi,
                                      const char *b, int blo, int bhi)
{
    if (alo >= ahi || blo >= bhi) return 0;
    int besti = alo, bestj = blo, best = 0;
    uint8_t prev[17] = {0}, row[17];       // [j + 1]: block length ending at j
    for (int i = alo; i < ahi; i++) {
        memset(row, 0, sizeof row);
        for (int j = blo; j < bhi; j++) {
            if (a[i] != b[j]) continue;
            const int k = row[j + 1] = (uint8_t)(prev[j] + 1);
            if (k > best) { besti = i - k + 1; bestj = j - k + 1; best = k; }
        }
        memcpy(prev, row, sizeof prev);
    }
    if (!best) return 0;
    return best + kiss_spelled_blocks(a, alo, besti, b, blo, bestj)
                + kiss_spelled_blocks(a, besti + best, ahi, b, bestj + best, bhi);
}

static inline bool kiss_spelled_alike(const char *typed, const char *x)
{
    if (!typed || !x || !strcmp(typed, x)) return false;
    const int lt = (int)strlen(typed), lx = (int)strlen(x);
    if (lt > 16 || lx > 16 || !lt || !lx) return false;
    // 2m / (lx + lt) >= 0.65, in whole numbers: 40m >= 13 (lx + lt). The
    // matched letters are at most the shorter word, and at most the letters
    // both words share (difflib's real_quick_ratio and quick_ratio): either
    // under the cutoff rules the word out without finding the blocks. The
    // letter count holds for lowercase a to z only, as every list word is.
    const int need = 13 * (lx + lt);
    if (40 * (lx < lt ? lx : lt) < need) return false;
    uint8_t have[26] = {0};
    int shared = 0;
    for (int i = 0; i < lt; i++) if (typed[i] >= 'a' && typed[i] <= 'z') have[typed[i] - 'a']++;
    for (int i = 0; i < lx; i++)
        if (x[i] >= 'a' && x[i] <= 'z' && have[x[i] - 'a']) { have[x[i] - 'a']--; shared++; }
    if (40 * shared < need) return false;
    return 40 * kiss_spelled_blocks(x, 0, lx, typed, 0, lt) >= need;
}
