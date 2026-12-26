// Run a target on saved inputs, with no fuzzer: how a find is looked at on a
// Mac, whose compiler has no libFuzzer.
//   bash sim/fuzz/build.sh replay && $KISS_SIM_TMP/replay_psbt <file>...
// Exit code 2 means a file could not be read, so nothing is said about it.
#include "fuzz.h"

__attribute__((weak)) int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    (void)argc; (void)argv;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s <file>...\n", argv[0]); return 2; }
    LLVMFuzzerInitialize(&argc, &argv);
    for (int i = 1; i < argc; i++) {
        static uint8_t b[1 << 20];
        FILE *f = fopen(argv[i], "rb");
        if (!f) { perror(argv[i]); return 2; }
        size_t n = fread(b, 1, sizeof b, f);
        if (ferror(f)) { perror(argv[i]); return 2; }
        if (n == sizeof b) { fprintf(stderr, "%s: too big\n", argv[i]); return 2; }
        fclose(f);
        uint8_t *x = fz_copy(b, n);
        printf("%s: %zu bytes\n", argv[i], n);
        fflush(stdout);
        LLVMFuzzerTestOneInput(x, n);
        free(x);
    }
    printf("ran %d\n", argc - 1);
    return 0;
}
