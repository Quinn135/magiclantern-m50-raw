/* Fuzz crx_m50.c with damaged copies of a real frame (bit flips, garbage runs, truncation,
 * header damage). Build with -fsanitize=address,undefined: any out-of-bounds access aborts. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "crx_m50.h"
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb"); uint8_t h[16]; static uint8_t b[16 << 20]; int w = 0, ht = 0;
    uint8_t *frame = 0; uint32_t fsz = 0;
    while (fread(h, 1, 16, f) == 16) {
        uint32_t sz = rd32(h + 4); memcpy(b, h, 16); if (fread(b + 16, 1, sz - 16, f) != sz - 16) break;
        if (!memcmp(h, "RAWI", 4)) { w = b[16] | b[17] << 8; ht = b[18] | b[19] << 8; }
        if (!memcmp(h, "VIDF", 4)) { fsz = sz - 32 - rd32(b + 28); frame = malloc(fsz); memcpy(frame, b + 32 + rd32(b + 28), fsz); break; }
    }
    uint16_t *px = malloc((size_t)w * ht * 2); int32_t *wk = malloc(CRX_M50_WORK_WORDS(w) * 4);
    srand(argc > 3 ? atoi(argv[3]) : 1234); int res[16] = {0}; int iters = atoi(argv[2]);
    for (int it = 0; it < iters; it++) {
        uint32_t len = fsz;
        uint8_t *c = malloc(fsz); memcpy(c, frame, fsz);   /* exact-size heap copy: ASan sees overreads */
        int mode = it % 4;
        if (mode == 0) for (int k = 0; k < 1 + rand() % 50; k++) c[rand() % fsz] ^= 1 << (rand() % 8);   /* bit flips */
        if (mode == 1) { uint32_t o = rand() % fsz, n = rand() % 4096; for (uint32_t k = 0; k < n && o + k < fsz; k++) c[o + k] = rand(); }  /* garbage run */
        if (mode == 2) len = rand() % fsz;                                                     /* truncated */
        if (mode == 3) for (int k = 0; k < 4; k++) c[rand() % 128] = rand();                   /* header damage */
        uint8_t *t = malloc(len ? len : 1); memcpy(t, c, len); free(c);
        int r = crx_m50_decode(t, len, w, ht, px, -2, wk);
        res[-r < 16 && r <= 0 ? -r : 15]++;
        free(t);
    }
    printf("%d fuzzed frames: ok %d, header %d, rounded %d, unsupported %d, truncated %d, data %d\n", iters, res[0], res[2], res[3], res[4], res[5], res[6]);
}
