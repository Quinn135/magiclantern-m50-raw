/* Minimal stand-ins for the LibRaw types that crx_libraw.cpp uses, so the CRX decoder
 * builds on its own (no CR3 container parsing, data comes from memory). */
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

typedef unsigned char uchar;
typedef unsigned short ushort;
typedef long long INT64;

#define LIBRAW_EXCEPTION_IO_EOF 1
#define LIBRAW_EXCEPTION_IO_CORRUPT 2

/* in-memory stream: the decoder seeks/reads subband data through this */
class LibRaw_abstract_datastream
{
public:
  const uint8_t *data = 0;
  size_t size = 0, pos = 0;
  void lock() {}
  void unlock() {}
  int seek(INT64 o, int) { pos = (size_t)o; return 0; }
  int read(void *p, size_t sz, size_t n)
  {
    size_t k = sz * n;
    if (pos >= size) return 0;
    if (pos + k > size) k = size - pos;
    memcpy(p, data + pos, k);
    pos += k;
    return (int)(k / sz);
  }
};

typedef struct
{
  int32_t version;
  int32_t f_width;
  int32_t f_height;
  int32_t tileWidth;
  int32_t tileHeight;
  int32_t nBits;
  int32_t nPlanes;
  int32_t cfaLayout;
  int32_t encType;
  int32_t imageLevels;
  int32_t hasTileCols;
  int32_t hasTileRows;
  int32_t mdatHdrSize;
  int32_t medianBits;
} crx_data_header_t;

class LibRaw
{
public:
  /* CR3/CRX headers are big-endian */
  static unsigned sgetn(int n, uchar *s)
  {
    unsigned r = 0;
    for (int i = 0; i < n; i++) r = (r << 8) | s[i];
    return r;
  }
  int crxDecodePlane(void *p, uint32_t planeNumber);
};
