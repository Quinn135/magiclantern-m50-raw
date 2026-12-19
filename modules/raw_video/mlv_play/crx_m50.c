/*
 * Minimal Canon CRX decoder for EOS M50 lossless MLV frames (mlv_lite, videoClass flag 0x1000).
 *
 * Only what the M50 encoder setup produces is supported: CRX header version 1, one tile,
 * 4 planes (one per Bayer position), no wavelet levels, no rounded bits, "partial" subbands.
 * That path is LibRaw's crxDecodeTopLine / crxDecodeLine / crxDecodeSymbolL1; the code below
 * follows LibRaw 0.21.2 src/decoders/crx.cpp (Alexey Danilchenko, Alex Tutubalin; LGPL 2.1 /
 * CDDL), rewritten in plain C with the bitstream read straight from memory.
 *
 * Frame layout (modules/silent/lossless.c): CRX header (FF01 + 4 x (FF02 + FF03)) padded to
 * 64 bytes, then each plane's data padded to 64 bytes.
 *
 * Plain C99, no ML dependencies: the same file builds on the PC for testing (crx_m50_test.c).
 */
/* hot loop: the module build is -Os, this decoder wants speed on the camera */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize ("O2")
#endif
#include <stdint.h>
#include <string.h>
#include "crx_m50.h"

#define CRX_INLINE static inline __attribute__((always_inline))

typedef struct
{
    const uint8_t *buf;
    uint32_t size;          /* bytes available in buf */
    uint32_t pos;
    uint32_t bitData;
    int32_t bitsLeft;
} crx_bits_t;

static const uint32_t JS[32] = {1,    1,    1,     1,     2,     2,     2,      2,      4,      4,     4,
                                4,    8,    8,     8,     8,     0x10,  0x10,   0x20,   0x20,   0x40,  0x40,
                                0x80, 0x80, 0x100, 0x200, 0x400, 0x800, 0x1000, 0x2000, 0x4000, 0x8000};

static const uint32_t J[32] = {0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,    2,    3,    3,    3,    3,
                               4, 4, 5, 5, 6, 6, 7, 7, 8, 9, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};

CRX_INLINE uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
CRX_INLINE uint32_t be16(const uint8_t *p) { return p[0] << 8 | p[1]; }
CRX_INLINE int msb_index(uint32_t x) { return 31 - __builtin_clz(x); }   /* x != 0 */

CRX_INLINE int crx_get_zeros(crx_bits_t *b)
{
    int result = 0;
    if (b->bitData)
    {
        int nz = msb_index(b->bitData);
        result = 31 - nz;
        b->bitData = nz ? b->bitData << (32 - nz) : 0;   /* shift by 32 is undefined in C */
        b->bitsLeft -= 32 - nz;
        return result;
    }

    uint32_t bitsLeft = b->bitsLeft;
    uint32_t next = 0;
    for (;;)
    {
        while (b->pos + 4 <= b->size)
        {
            next = be32(b->buf + b->pos);
            b->pos += 4;
            if (next)
            {
                int nz = msb_index(next);
                result = bitsLeft + 31 - nz;
                b->bitData = (uint32_t)((uint64_t)next << (32 - nz));
                b->bitsLeft = nz;
                return result;
            }
            bitsLeft += 32;
        }
        if (b->size < b->pos + 1)
            return bitsLeft;                    /* out of data (LibRaw: same, "error") */
        next = b->buf[b->pos++];
        if (next)
            break;
        bitsLeft += 8;
    }
    int nz = msb_index(next);
    result = bitsLeft + 7 - nz;
    b->bitData = (uint32_t)((uint64_t)next << (32 - nz));
    b->bitsLeft = nz;
    return result;
}

CRX_INLINE uint32_t crx_get_bits(crx_bits_t *b, int bits)
{
    int bitsLeft = b->bitsLeft;
    uint32_t bitData = b->bitData;
    uint32_t result;

    if (bitsLeft < bits)
    {
        if (b->pos + 4 <= b->size)
        {
            uint32_t next = be32(b->buf + b->pos);
            b->pos += 4;
            b->bitsLeft = 32 - (bits - bitsLeft);
            /* LibRaw relies on x86 shifts here; (next >> 32) must be 0 when bitsLeft == 32 */
            result = ((bitsLeft >= 32 ? 0 : next >> bitsLeft) | bitData) >> (32 - bits);
            b->bitData = (bits - bitsLeft) >= 32 ? 0 : next << (bits - bitsLeft);
            return result;
        }
        do
        {
            if (b->pos >= b->size)
                break;
            bitsLeft += 8;
            bitData |= (uint32_t)b->buf[b->pos++] << (32 - bitsLeft);
        } while (bitsLeft < bits);
    }
    result = bitData >> (32 - bits);
    b->bitData = bits >= 32 ? 0 : bitData << bits;
    b->bitsLeft = bitsLeft - bits;
    return result;
}

CRX_INLINE int32_t crx_predict_k(int32_t prevK, int32_t bitCode)
{
    int32_t k = prevK - (bitCode < (1 << prevK >> 1)) + ((bitCode >> prevK) > 2) + ((bitCode >> prevK) > 5);
    return k < 15 ? k : 15;
}

CRX_INLINE uint32_t crx_read_code(crx_bits_t *b, int32_t k)
{
    uint32_t bitCode = crx_get_zeros(b);
    if (bitCode >= 41)
        bitCode = crx_get_bits(b, 21);
    else if (k)
        bitCode = crx_get_bits(b, k) | (bitCode << k);
    return bitCode;
}

typedef struct
{
    crx_bits_t bits;
    int width;
    int32_t *lineBuf0, *lineBuf1;
    int32_t sParam, kParam;
} crx_band_t;

/* run length of repeated symbols (shared by both line decoders) */
CRX_INLINE int crx_run_length(crx_band_t *p, int length, int *err)
{
    int nSyms = 0;
    if (crx_get_bits(&p->bits, 1))
    {
        nSyms = 1;
        while (crx_get_bits(&p->bits, 1))
        {
            nSyms += JS[p->sParam];
            if (nSyms > length)
            {
                nSyms = length;
                break;
            }
            if (p->sParam < 31)
                ++p->sParam;
            if (nSyms == length)
                break;
        }
        if (nSyms < length)
        {
            if (J[p->sParam])
                nSyms += crx_get_bits(&p->bits, J[p->sParam]);
            if (p->sParam > 0)
                --p->sParam;
            if (nSyms > length)
                *err = 1;
        }
    }
    return nSyms;
}

static int crx_decode_top_line(crx_band_t *p)
{
    int32_t length = p->width;
    p->lineBuf1[0] = 0;

    for (; length > 1; --length)
    {
        if (p->lineBuf1[0])
            p->lineBuf1[1] = p->lineBuf1[0];
        else
        {
            int err = 0;
            int nSyms = crx_run_length(p, length, &err);
            if (err) return -1;
            if (nSyms)
            {
                length -= nSyms;
                while (nSyms-- > 0)
                {
                    p->lineBuf1[1] = p->lineBuf1[0];
                    ++p->lineBuf1;
                }
                if (length <= 0)
                    break;
            }
            p->lineBuf1[1] = 0;
        }

        uint32_t bitCode = crx_read_code(&p->bits, p->kParam);
        p->lineBuf1[1] += -(int32_t)(bitCode & 1) ^ (int32_t)(bitCode >> 1);
        p->kParam = crx_predict_k(p->kParam, bitCode);
        ++p->lineBuf1;
    }

    if (length == 1)
    {
        p->lineBuf1[1] = p->lineBuf1[0];
        uint32_t bitCode = crx_read_code(&p->bits, p->kParam);
        p->lineBuf1[1] += -(int32_t)(bitCode & 1) ^ (int32_t)(bitCode >> 1);
        p->kParam = crx_predict_k(p->kParam, bitCode);
        ++p->lineBuf1;
    }

    p->lineBuf1[1] = p->lineBuf1[0] + 1;
    return 0;
}

CRX_INLINE void crx_symbol_l1(crx_band_t *p, int doMedianPrediction, int notEOL)
{
    if (doMedianPrediction)
    {
        int32_t symb[4];
        int32_t delta = p->lineBuf0[1] - p->lineBuf0[0];
        symb[2] = p->lineBuf1[0];
        symb[0] = symb[1] = delta + symb[2];
        symb[3] = p->lineBuf0[1];
        p->lineBuf1[1] = symb[(((p->lineBuf0[0] < p->lineBuf1[0]) ^ (delta < 0)) << 1) +
                              ((p->lineBuf1[0] < p->lineBuf0[1]) ^ (delta < 0))];
    }
    else
        p->lineBuf1[1] = p->lineBuf0[1];

    uint32_t bitCode = crx_read_code(&p->bits, p->kParam);
    p->lineBuf1[1] += -(int32_t)(bitCode & 1) ^ (int32_t)(bitCode >> 1);

    if (notEOL)
    {
        int32_t nextDelta = (p->lineBuf0[2] - p->lineBuf0[1]) * 2;   /* LibRaw: << 1 (UB if negative) */
        bitCode = (bitCode + (nextDelta < 0 ? -nextDelta : nextDelta)) >> 1;
        ++p->lineBuf0;
    }

    p->kParam = crx_predict_k(p->kParam, bitCode);
    ++p->lineBuf1;
}

static int crx_decode_line(crx_band_t *p)
{
    int length = p->width;
    p->lineBuf1[0] = p->lineBuf0[1];

    for (; length > 1; --length)
    {
        if (p->lineBuf1[0] != p->lineBuf0[1] || p->lineBuf1[0] != p->lineBuf0[2])
        {
            crx_symbol_l1(p, 1, 1);
        }
        else
        {
            int err = 0;
            int nSyms = crx_run_length(p, length, &err);
            if (err) return -1;
            if (nSyms)
            {
                length -= nSyms;
                p->lineBuf0 += nSyms;
                while (nSyms-- > 0)
                {
                    p->lineBuf1[1] = p->lineBuf1[0];
                    ++p->lineBuf1;
                }
            }
            if (length > 0)
                crx_symbol_l1(p, 0, (length > 1));
        }
    }

    if (length == 1)
        crx_symbol_l1(p, 1, 0);

    p->lineBuf1[1] = p->lineBuf1[0] + 1;
    return 0;
}

int crx_m50_decode(const uint8_t *frame, uint32_t frame_size, int width, int height,
                   uint16_t *out, int out_shift, int32_t *work)
{
    if ((width & 1) || (height & 1) || width < 44 || height < 44) return CRX_M50_ERR_SIZE;
    if (frame_size < 128) return CRX_M50_ERR_HEADER;

    /* header: FF01 tile, then FF02 plane + FF03 subband for each of the 4 planes */
    const uint8_t *h = frame;
    if (be16(h) != 0xFF01 || be16(h + 2) != 8 || be16(h + 8) != 0) return CRX_M50_ERR_HEADER;
    h += 12;

    uint32_t plane_size[4], band_size[4];
    for (int pl = 0; pl < 4; pl++)
    {
        if (be16(h) != 0xFF02 || be16(h + 2) != 8) return CRX_M50_ERR_HEADER;
        if ((h[8] >> 4) != pl) return CRX_M50_ERR_HEADER;
        if (h[8] & 6) return CRX_M50_ERR_ROUNDED;          /* rounded bits: not supported */
        if (!(h[8] & 8)) return CRX_M50_ERR_UNSUPPORTED;     /* non-"partial" planes use another decoder */
        plane_size[pl] = be32(h + 4);
        h += 12;
        if (be16(h) != 0xFF03 || be16(h + 2) != 8) return CRX_M50_ERR_HEADER;
        if (h[8] >> 4) return CRX_M50_ERR_UNSUPPORTED;      /* more than one subband = wavelet levels */
        uint32_t bitData = be32(h + 8);
        uint32_t sb = be32(h + 4);
        if ((bitData & 0x7FFFF) > sb) return CRX_M50_ERR_HEADER;
        band_size[pl] = sb - (bitData & 0x7FFFF);
        h += 12;
    }

    const int pw = width / 2, ph = height / 2;
    const int lineLength = pw + 2;
    /* plane -> position in each 2x2 Bayer cell, as LibRaw's cfaLayout 1 */
    static const int off_x[4] = { 1, 0, 1, 0 };
    static const int off_y[4] = { 0, 0, 1, 1 };

    uint32_t pos = ((uint32_t)(h - frame) + 63) & ~63u;
    for (int pl = 0; pl < 4; pl++)
    {
        /* overflow-safe: a damaged header can give a size near 4 GB (pos + size would wrap) */
        if (pos > frame_size || band_size[pl] > frame_size - pos) return CRX_M50_ERR_TRUNCATED;

        crx_band_t p;
        memset(&p, 0, sizeof(p));
        p.bits.buf = frame + pos;
        p.bits.size = band_size[pl];
        p.width = pw;

        int32_t *bufA = work, *bufB = work + lineLength;
        memset(work, 0, sizeof(int32_t) * (2 * lineLength + 4));

        for (int y = 0; y < ph; y++)
        {
            int32_t *lineOut;
            if (y == 0)
            {
                p.lineBuf0 = bufA;
                p.lineBuf1 = bufB;
                lineOut = p.lineBuf1 + 1;
                if (crx_decode_top_line(&p)) return CRX_M50_ERR_DATA;
            }
            else
            {
                if (y & 1) { p.lineBuf1 = bufA; p.lineBuf0 = bufB; }
                else       { p.lineBuf0 = bufA; p.lineBuf1 = bufB; }
                lineOut = p.lineBuf1 + 1;
                if (crx_decode_line(&p)) return CRX_M50_ERR_DATA;
            }

            /* 16-bit samples are centred on 32768 (median), then scaled to the output range */
            uint16_t *o = out + (size_t)(2 * y + off_y[pl]) * width + off_x[pl];
            for (int x = 0; x < pw; x++)
            {
                int32_t v = 32768 + lineOut[x];
                if (v < 0) v = 0;
                if (v > 65535) v = 65535;
                if (out_shift > 0) v <<= out_shift;
                else if (out_shift < 0) v = (v + (1 << (-out_shift - 1))) >> -out_shift;
                o[2 * x] = v > 0xFFFF ? 0xFFFF : v;
            }
        }
        if (plane_size[pl] > frame_size) return CRX_M50_ERR_TRUNCATED;
        pos += (plane_size[pl] + 63) & ~63u;
    }
    return 0;
}

int crx_m50_guess_shift(const uint16_t *px, int n)
{
    /* 0.5th percentile of the non-zero samples (every 7th pixel), from a 64-wide histogram:
     * the darkest real pixels sit just under the black level, ~2047 for 14-bit, ~512 for 12-bit
     * and ~128 for 10-bit data. A plain minimum is fooled by a few defective near-zero pixels. */
    uint32_t hist[256];
    uint32_t total = 0;
    memset(hist, 0, sizeof(hist));
    for (int i = 0; i < n; i += 7)
    {
        uint32_t v = px[i];
        if (!v) continue;
        hist[v >= 16384 ? 255 : v >> 6]++;
        total++;
    }
    if (!total) return 0;
    uint32_t want = total / 200 + 1, acc = 0;
    int p = 0;
    for (p = 0; p < 256; p++)
    {
        acc += hist[p];
        if (acc >= want) break;
    }
    int level = p << 6;
    if (level < 300) return 4;      /* 10-bit -> 14-bit */
    if (level < 1200) return 2;     /* 12-bit -> 14-bit */
    return 0;                       /* already 14-bit */
}
