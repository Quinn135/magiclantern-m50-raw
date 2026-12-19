/* Minimal CRX decoder for EOS M50 lossless MLV frames, see crx_m50.c */
#ifndef CRX_M50_H
#define CRX_M50_H
#include <stdint.h>

#define CRX_M50_ERR_SIZE        -1
#define CRX_M50_ERR_HEADER      -2
#define CRX_M50_ERR_ROUNDED     -3   /* "rounded bits" frames (older builds): not supported */
#define CRX_M50_ERR_UNSUPPORTED -4
#define CRX_M50_ERR_TRUNCATED   -5
#define CRX_M50_ERR_DATA        -6

/* words of int32 scratch space crx_m50_decode needs */
#define CRX_M50_WORK_WORDS(width) ((width) + 8)

/* Decode one frame into width x height 16-bit pixels (Bayer, row-major).
 * out_shift: applied to the 16-bit samples, e.g. -2 for 14-bit lossless (samples = pixel << 2,
 * rounded), +2 for 12-bit lossless (samples = pixel >> 2, back to 14-bit range), 0 for plain.
 * work: CRX_M50_WORK_WORDS(width) int32s. Returns 0 or a CRX_M50_ERR_* code. */
int crx_m50_decode(const uint8_t *frame, uint32_t frame_size, int width, int height,
                   uint16_t *out, int out_shift, int32_t *work);

/* Compact (flag 0x4000) clips: the EDMAC pack setting they use was not measured yet; per
 * edmac-d8.c it is probably 10-bit (pixel >> 4). Guess the sample depth from decoded 16-bit
 * pixels (out_shift 0) and return the left shift that brings them to 14-bit: 4, 2 or 0. */
int crx_m50_guess_shift(const uint16_t *px, int n);
#endif
