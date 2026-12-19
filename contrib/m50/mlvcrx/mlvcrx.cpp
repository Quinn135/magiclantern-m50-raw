/*
 * mlvcrx: convert an EOS M50 lossless (Canon CRX) MLV into a plain uncompressed 14-bit MLV
 * that MLV App, mlv_dump, etc. can read.
 *
 * M50 mlv_lite lossless frames (videoClass flag 0x1000, see modules/silent/lossless.c):
 *   CRX mdat header (FF01 tile / FF02 plane / FF03 subband, 108 B) padded to 64 B,
 *   then each of the 4 planes (size = FF02 compSize) padded to 64 B.
 *   Encoder: 1 tile, 4 planes, 16-bit samples, no wavelet levels, CRX version 1.
 *   flag 0x2000 clear: samples = pixel14 << 2 (rounded-bits field may add +-1)
 *   flag 0x2000 set:   samples = pixel14 >> 2 (12-bit)
 *
 * Decoder: LibRaw's CRX code (crx_libraw.cpp, LGPL 2.1 / CDDL).
 *
 * usage: mlvcrx in.MLV out.MLV [--cfa N] [--frames N]
 */
#include "crx_libraw.cpp"
extern "C" {
#include "../../../modules/raw_video/mlv_play/crx_m50.h"
}

#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cmath>
#include <algorithm>
#include <thread>
#include <atomic>

#define FLAG_LJ92     0x20
#define FLAG_M50_CRX  0x1000
#define FLAG_M50_12   0x2000
#define FLAG_M50_PLAIN 0x4000   /* compact test mode: 10/12/14-bit samples, depth detected */

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint32_t be(const uint8_t *p, int n) { uint32_t r = 0; for (int i = 0; i < n; i++) r = r << 8 | p[i]; return r; }
static int pad64(int x) { return (x + 63) & ~63; }

/* decode one CRX frame into width x height 16-bit samples; 0 = ok */
static int crx_decode_frame(const uint8_t *frame, size_t frame_size, int width, int height, int cfa,
                            std::vector<uint16_t> &out, std::vector<uint8_t> &tmp)
{
  /* walk the header: FF01, then FF02 + FF03 per plane */
  const uint8_t *p = frame;
  if (frame_size < 128 || be(p, 2) != 0xFF01 || be(p + 2, 2) != 8) return -1;
  int nplanes = 0;
  uint32_t comp_size[4];
  p += 12;
  while (nplanes < 4 && be(p, 2) == 0xFF02)
  {
    comp_size[nplanes++] = be(p + 4, 4);
    p += 12;
    while (be(p, 2) == 0xFF03 || be(p, 2) == 0xFF13)
      p += 4 + be(p + 2, 2);
  }
  int hdr_size = (int)(p - frame);
  if (nplanes != 4) return -2;
  /* rounded-bits frames (older M50 builds set this from the 2nd frame of a take): LibRaw's
   * rounded decoder loses sync on them after ~1 line, so refuse instead of writing garbage */
  if (!getenv("MLVCRX_ROUND"))
    for (const uint8_t *q = frame + 12; q < frame + hdr_size; q += 4 + be(q + 2, 2))
      if (be(q, 2) == 0xFF02 && (q[8] & 6)) return -10;
  if (getenv("MLVCRX_ROUND"))
  {
    /* experiment: force the rounded-bits field of every plane header */
    int f = atoi(getenv("MLVCRX_ROUND"));
    for (uint8_t *q = (uint8_t *)frame + 12; q < frame + hdr_size; q += 4 + be(q + 2, 2))
      if (be(q, 2) == 0xFF02) q[8] = (q[8] & ~6) | (f << 1);
  }

  /* repack without the 64-byte padding, so LibRaw's offsets (header, then planes back to back) hold */
  size_t total = hdr_size;
  for (int i = 0; i < 4; i++) total += comp_size[i];
  tmp.assign(total, 0);
  memcpy(tmp.data(), frame, hdr_size);
  size_t src = pad64(hdr_size), dst = hdr_size;
  for (int i = 0; i < 4; i++)
  {
    if (src + comp_size[i] > frame_size) return -3;
    memcpy(tmp.data() + dst, frame + src, comp_size[i]);
    src += pad64(comp_size[i]);
    dst += comp_size[i];
  }

  LibRaw_abstract_datastream stream;
  stream.data = tmp.data();
  stream.size = tmp.size();

  crx_data_header_t hdr;
  memset(&hdr, 0, sizeof(hdr));
  hdr.version = 0x100;
  hdr.f_width = width / 2;      /* per plane, as crxLoadRaw does for 4 planes */
  hdr.f_height = height / 2;
  hdr.tileWidth = width / 2;
  hdr.tileHeight = height / 2;
  hdr.nBits = 16;
  hdr.nPlanes = 4;
  hdr.cfaLayout = cfa;
  hdr.encType = 0;
  hdr.imageLevels = 0;
  hdr.mdatHdrSize = hdr_size;
  hdr.medianBits = 16;

  out.assign((size_t)width * height, 0);
  CrxImage img;
  memset(&img, 0, sizeof(img));
  img.input = &stream;
  int ret = 0;
  try
  {
    if (crxSetupImageData(&hdr, &img, (int16_t *)out.data(), 0, (uint32_t)tmp.size(), tmp.data(), hdr_size))
      ret = -4;
    else
    {
      LibRaw lr;
      for (int pl = 0; pl < 4 && !ret; pl++)
        if (lr.crxDecodePlane(&img, pl)) ret = -5;
    }
  }
  catch (...) { ret = -6; }
  crxFreeImageData(&img);
  return ret;
}

/* ML raw layout: MSB-first bit stream stored in 16-bit little-endian words */
static void pack_bits(const std::vector<uint16_t> &px, int bpp, std::vector<uint8_t> &out)
{
  size_t n = px.size();
  out.assign(n * bpp / 8 + 2, 0);
  uint16_t *w = (uint16_t *)out.data();
  uint64_t acc = 0;
  int bits = 0;
  size_t wi = 0;
  uint32_t mask = (1u << bpp) - 1;
  for (size_t i = 0; i < n; i++)
  {
    acc = (acc << bpp) | (px[i] & mask);
    bits += bpp;
    while (bits >= 16) { bits -= 16; w[wi++] = (uint16_t)(acc >> bits); }
  }
  if (bits) w[wi++] = (uint16_t)(acc << (16 - bits));
  out.resize(n * bpp / 8);
}

static void unpack_bits(const uint8_t *in, size_t n, int bpp, std::vector<uint16_t> &px)
{
  px.resize(n);
  const uint16_t *w = (const uint16_t *)in;
  uint64_t acc = 0;
  int bits = 0;
  size_t wi = 0;
  uint32_t mask = (1u << bpp) - 1;
  for (size_t i = 0; i < n; i++)
  {
    while (bits < bpp) { acc = (acc << 16) | w[wi++]; bits += 16; }
    bits -= bpp;
    px[i] = (acc >> bits) & mask;
  }
}

/* The M50 LV raw has pixels that read exactly 0 (some fixed, some changing per frame).
 * A real pixel never reads 0 (black is ~2047), so fill them from the same-colour
 * neighbours 2 px away. Returns the number of pixels filled. */
/* 4K movie slowed below Canon's rate (12/15 fps): the sensor slips one row, at the top or partway
 * down a frame, so from there on the colour pattern is flipped (greens on the R/B sites): the frame
 * shows pink, whole or from some row down. The picture is all there. Per row pair, which diagonal
 * holds the greens; a 2-state best path (switching costs, so flat areas follow their neighbours)
 * splits the frame into normal and flipped parts; each flipped part moves back one row, the way
 * that matches the previous frame. Returns the rows moved. */
static long fix_row_slips(std::vector<uint16_t> &px, int w, int h, const std::vector<uint16_t> &prev)
{
  if (w < 64 || h < 64) return 0;
  int np = h / 2;
  std::vector<float> sc(np);
  for (int i = 0; i < np; i++)
  {
    const uint16_t *a = &px[(size_t)2 * i * w], *b = a + w;
    long d1 = 0, d2 = 0, lv = 0;
    for (int x = 0; x + 1 < w; x += 2)
    {
      d1 += abs((int)a[x + 1] - (int)b[x]);       /* Gr vs Gb: greens of a normal row pair */
      d2 += abs((int)a[x] - (int)b[x + 1]);       /* R vs B sites: greens of a flipped one */
      lv += (int)a[x + 1] + (int)b[x] - (int)a[x] - (int)b[x + 1];   /* greens are brighter in raw */
    }
    sc[i] = (float)(d2 - d1) / (float)(d1 + d2 + 1);   /* > 0: normal, < 0: flipped */
    if ((sc[i] < 0) != (lv < 0)) sc[i] = 0;            /* both tests must agree */
  }
  const float P = 4.0f;                               /* cost of a switch, in row pairs of certainty */
  std::vector<uint8_t> from(2 * np);
  float c0 = -sc[0], c1 = sc[0];
  for (int i = 1; i < np; i++)
  {
    float n0 = std::min(c0, c1 + P), n1 = std::min(c1, c0 + P);
    from[2 * i] = c0 <= c1 + P ? 0 : 1;
    from[2 * i + 1] = c1 <= c0 + P ? 1 : 0;
    c0 = n0 - sc[i]; c1 = n1 + sc[i];
  }
  std::vector<uint8_t> st(np);
  st[np - 1] = c1 < c0;
  for (int i = np - 1; i > 0; i--) st[i - 1] = from[2 * i + st[i]];
  long moved = 0;
  for (int i = 0; i < np;)
  {
    if (!st[i]) { i++; continue; }
    int j = i;
    while (j < np && st[j]) j++;
    int y0 = 2 * i, y1 = 2 * j;                       /* rows [y0, y1) are one row off */
    /* weak parts (dark or flat rows, binned readouts) stay as they are: real slips score 50+ */
    float e = 0;
    for (int k = i; k < j; k++) e -= sc[k];
    if (getenv("MLVCRX_SLIPDBG")) fprintf(stderr, "seg %d..%d evidence %.1f\n", y0, y1, e);
    if (e < 15) { i = j; continue; }
    int dir = 1;
    if (prev.size() == px.size())
    {
      long up = 0, down = 0;
      for (int y = std::max(y0, 1); y < std::min(y1, h - 1); y += 2)
        for (int x = 0; x < w; x += 3)
        {
          int p = prev[(size_t)y * w + x];
          up += abs((int)px[(size_t)(y + 1) * w + x] - p);
          down += abs((int)px[(size_t)(y - 1) * w + x] - p);
        }
      dir = up <= down ? 1 : -1;
    }
    if (dir > 0)
      for (int y = y0; y < y1; y++)
        memcpy(&px[(size_t)y * w], &px[(size_t)(y + 1 < h ? y + 1 : y - 1) * w], (size_t)w * 2);
    else
      for (int y = y1 - 1; y >= y0; y--)
        memcpy(&px[(size_t)y * w], &px[(size_t)(y > 0 ? y - 1 : y + 1) * w], (size_t)w * 2);
    moved += y1 - y0;
    i = j;
  }
  return moved;
}

static long fix_zero_pixels(std::vector<uint16_t> &px, int w, int h)
{
  long n = 0;
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++)
    {
      uint16_t &v = px[(size_t)y * w + x];
      if (v) continue;
      int sum = 0, cnt = 0;
      static const int d[4][2] = { {-2, 0}, {2, 0}, {0, -2}, {0, 2} };
      for (auto &o : d)
      {
        int xx = x + o[0], yy = y + o[1];
        if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
        uint16_t q = px[(size_t)yy * w + xx];
        if (q) { sum += q; cnt++; }
      }
      if (cnt) { v = sum / cnt; n++; }
    }
  return n;
}


/* ---------------------------------------------------------------------------------------------
 * CinemaDNG output: one uncompressed 16-bit DNG per frame, values at the clip's own bit depth.
 * Colour: the M50 matrix ML uses (src/raw.c, from LibRaw colordata.cpp), D65 as-shot neutral
 * (the M50's MLV WBAL block holds no usable gains in auto WB). DefaultScale carries the
 * binning/skipping from RAWC, e.g. 1 x 5/3 for Open Gate, so DNG readers can unsqueeze it.
 * ------------------------------------------------------------------------------------------- */
struct dng_info
{
  int width, height, bits, black, white;
  int scale_num, scale_den;        /* vertical DefaultScale (horizontal is 1) */
  int fps_num, fps_den;
  int frame_index;                 /* for the CinemaDNG timecode */
  std::string reel;                /* clip name, CinemaDNG ReelName */
  uint32_t iso = 0;             /* EXPO isoValue (ML sets it when it controls the gain) */
  uint64_t shutter_us = 0;      /* EXPO shutterValue */
};

static const int m50_cm[9] = { 8532, -701, -1167, -4095, 11879, 2508, -797, 2424, 7010 };   /* /10000, XYZ -> cam */

struct tiff_writer
{
  std::vector<uint8_t> b;
  struct ent { uint16_t tag, type; uint32_t count; std::vector<uint8_t> data; };
  std::vector<ent> ents;
  static int tsize(int type) { return (type == 3) ? 2 : (type == 4 || type == 9) ? 4 : (type == 5 || type == 10) ? 8 : 1; }
  void add(uint16_t tag, uint16_t type, uint32_t count, const void *data)
  {
    ent e; e.tag = tag; e.type = type; e.count = count;
    e.data.assign((const uint8_t *)data, (const uint8_t *)data + count * tsize(type));
    ents.push_back(e);
  }
  void ascii(uint16_t tag, const char *str) { add(tag, 2, (uint32_t)strlen(str) + 1, str); }
  void u16(uint16_t tag, uint16_t v) { add(tag, 3, 1, &v); }
  void u32(uint16_t tag, uint32_t v) { add(tag, 4, 1, &v); }
};

static void put16(std::vector<uint8_t> &b, uint16_t v) { b.push_back(v); b.push_back(v >> 8); }
static void put32(std::vector<uint8_t> &b, uint32_t v) { for (int i = 0; i < 4; i++) b.push_back(v >> (8 * i)); }

static int write_dng(const char *path, const std::vector<uint16_t> &px, const dng_info &d)
{
  tiff_writer t;
  uint32_t img_bytes = (uint32_t)d.width * d.height * 2;
  uint8_t cfa_dim_raw[4]; uint16_t cfa_dim[2] = { 2, 2 }; memcpy(cfa_dim_raw, cfa_dim, 4);
  uint8_t cfa[4] = { 0, 1, 1, 2 };                     /* RGGB */
  uint8_t ver[4] = { 1, 4, 0, 0 }, bver[4] = { 1, 1, 0, 0 };
  int32_t cm[18];
  for (int i = 0; i < 9; i++) { cm[2 * i] = m50_cm[i]; cm[2 * i + 1] = 10000; }
  /* as-shot neutral for D65: camera RGB of XYZ white (0.95047, 1, 1.08883), normalised to G */
  double xyz[3] = { 0.95047, 1.0, 1.08883 }, cam[3];
  for (int r = 0; r < 3; r++) { cam[r] = 0; for (int c = 0; c < 3; c++) cam[r] += m50_cm[3 * r + c] / 10000.0 * xyz[c]; }
  uint32_t neutral[6];
  for (int i = 0; i < 3; i++) { neutral[2 * i] = (uint32_t)(cam[i] / cam[1] * 1000000 + 0.5); neutral[2 * i + 1] = 1000000; }
  uint32_t scale[4] = { 1, 1, (uint32_t)d.scale_num, (uint32_t)d.scale_den };
  int32_t fps[2] = { d.fps_num, d.fps_den };

  t.u32(254, 0);                       /* NewSubFileType: main image */
  t.u32(256, d.width);
  t.u32(257, d.height);
  t.u16(258, 16);
  t.u16(259, 1);                       /* uncompressed */
  t.u16(262, 32803);                   /* CFA */
  t.ascii(271, "Canon");
  t.ascii(272, "Canon EOS M50");
  t.u32(273, 0);                       /* StripOffsets, patched below */
  t.u16(274, 1);
  t.u16(277, 1);
  t.u32(278, d.height);
  t.u32(279, img_bytes);
  t.u16(284, 1);
  t.ascii(305, "mlvcrx (Magic Lantern M50)");
  t.add(33421, 3, 2, cfa_dim);
  t.add(33422, 1, 4, cfa);
  t.add(50706, 1, 4, ver);
  t.add(50707, 1, 4, bver);
  t.ascii(50708, "Canon EOS M50");
  t.u32(50714, d.black);
  t.u32(50717, d.white);
  t.add(50718, 5, 2, scale);
  t.add(50721, 10, 9, cm);
  t.add(50728, 5, 3, neutral);
  t.u16(50778, 21);                    /* CalibrationIlluminant1: D65 */
  /* CinemaDNG TimeCodes: SMPTE 12M, BCD frames / seconds / minutes / hours, from the frame index */
  {
    int ifps = (d.fps_num + d.fps_den / 2) / d.fps_den;
    if (ifps < 1) ifps = 1;
    int f = d.frame_index % ifps, sec = d.frame_index / ifps;
    int ss = sec % 60, mm = (sec / 60) % 60, hh = (sec / 3600) % 24;
    uint8_t tc[8] = { (uint8_t)((f / 10) << 4 | f % 10), (uint8_t)((ss / 10) << 4 | ss % 10),
                      (uint8_t)((mm / 10) << 4 | mm % 10), (uint8_t)((hh / 10) << 4 | hh % 10), 0, 0, 0, 0 };
    t.add(51043, 1, 8, tc);
  }
  t.add(51044, 10, 1, fps);            /* CinemaDNG FrameRate */
  if (d.iso) t.u16(34855, (uint16_t)(d.iso > 65535 ? 65535 : d.iso));   /* ISOSpeedRatings */
  if (d.shutter_us)
  {
    uint32_t et[2] = { (uint32_t)d.shutter_us, 1000000 };
    t.add(33434, 5, 1, et);             /* ExposureTime */
  }
  if (!d.reel.empty()) t.ascii(51081, d.reel.c_str());   /* CinemaDNG ReelName */

  /* TIFF wants IFD entries in ascending tag order */
  std::stable_sort(t.ents.begin(), t.ents.end(), [](const tiff_writer::ent &x, const tiff_writer::ent &y) { return x.tag < y.tag; });

  /* layout: header (8), IFD, then out-of-line tag data, then the image */
  std::vector<uint8_t> &b = t.b;
  b = { 'I', 'I', 42, 0 };
  put32(b, 8);
  uint32_t n = (uint32_t)t.ents.size();
  uint32_t ifd_size = 2 + n * 12 + 4;
  uint32_t extra = 8 + ifd_size;
  std::vector<uint8_t> tail;
  put16(b, n);
  size_t strip_entry = 0;
  for (auto &e : t.ents)
  {
    put16(b, e.tag); put16(b, e.type); put32(b, e.count);
    if (e.tag == 273) strip_entry = b.size();
    if (e.data.size() <= 4)
    {
      std::vector<uint8_t> v = e.data; v.resize(4, 0);
      b.insert(b.end(), v.begin(), v.end());
    }
    else
    {
      if (tail.size() & 1) tail.push_back(0);
      put32(b, extra + (uint32_t)tail.size());
      tail.insert(tail.end(), e.data.begin(), e.data.end());
    }
  }
  put32(b, 0);                         /* no next IFD */
  b.insert(b.end(), tail.begin(), tail.end());
  while (b.size() & 15) b.push_back(0);
  uint32_t img_off = (uint32_t)b.size();
  b[strip_entry] = img_off; b[strip_entry + 1] = img_off >> 8; b[strip_entry + 2] = img_off >> 16; b[strip_entry + 3] = img_off >> 24;

  FILE *f = fopen(path, "wb");
  if (!f) { perror(path); return -1; }
  int ok = fwrite(b.data(), 1, b.size(), f) == b.size() &&
           fwrite(px.data(), 2, px.size(), f) == px.size();   /* little-endian host */
  fclose(f);
  return ok ? 0 : -1;
}


/* ---------------------------------------------------------------------------------------------
 * Quick preview: half-resolution superpixel debayer (one RGB pixel per 2x2 RGGB cell), D65
 * white balance and the M50 matrix to sRGB, sRGB gamma, vertical unsqueeze from RAWC, then
 * raw RGB frames piped into ffmpeg (H.264). For skimming takes, not for grading.
 * ------------------------------------------------------------------------------------------- */
struct preview_writer
{
  FILE *pipe = NULL;
  int out_w = 0, out_h = 0;
  float cam2srgb[9];
  float wb[3];
  std::vector<uint8_t> rgb;
  std::vector<uint8_t> lut8;      /* linear 0..65535 (16 bit) -> sRGB 8-bit, via 4096 steps */

  int open(const char *path, int w, int h, int scale_num, int scale_den, int fps_num, int fps_den)
  {
    out_w = (w / 2) & ~1;
    out_h = ((int)((long long)(h / 2) * scale_num / scale_den)) & ~1;
    /* XYZ(D65) -> linear sRGB */
    static const double xyz2srgb[9] = { 3.2404542, -1.5371385, -0.4985314, -0.9692660, 1.8760108, 0.0415560,
                                        0.0556434, -0.2040259, 1.0572252 };
    /* camera -> XYZ = inverse of the M50 matrix (XYZ -> camera), rows normalised so white stays white */
    double m[9], inv[9];
    for (int i = 0; i < 9; i++) m[i] = m50_cm[i] / 10000.0;
    double det = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
    inv[0] = (m[4] * m[8] - m[5] * m[7]) / det; inv[1] = (m[2] * m[7] - m[1] * m[8]) / det; inv[2] = (m[1] * m[5] - m[2] * m[4]) / det;
    inv[3] = (m[5] * m[6] - m[3] * m[8]) / det; inv[4] = (m[0] * m[8] - m[2] * m[6]) / det; inv[5] = (m[2] * m[3] - m[0] * m[5]) / det;
    inv[6] = (m[3] * m[7] - m[4] * m[6]) / det; inv[7] = (m[1] * m[6] - m[0] * m[7]) / det; inv[8] = (m[0] * m[4] - m[1] * m[3]) / det;
    /* white balance: camera neutral for D65, as in the DNG AsShotNeutral */
    double xyz[3] = { 0.95047, 1.0, 1.08883 }, cam[3];
    for (int r = 0; r < 3; r++) { cam[r] = 0; for (int c = 0; c < 3; c++) cam[r] += m[3 * r + c] * xyz[c]; }
    for (int i = 0; i < 3; i++) wb[i] = (float)(cam[1] / cam[i]);
    /* cam (white balanced) -> sRGB: xyz2srgb * inv * diag(neutral), then normalise rows to sum 1 */
    double t[9];
    for (int r = 0; r < 3; r++)
      for (int c = 0; c < 3; c++)
      {
        double v = 0;
        for (int k = 0; k < 3; k++) v += xyz2srgb[3 * r + k] * inv[3 * k + c];
        t[3 * r + c] = v * (cam[c] / cam[1]);
      }
    for (int r = 0; r < 3; r++)
    {
      double sum = t[3 * r] + t[3 * r + 1] + t[3 * r + 2];
      for (int c = 0; c < 3; c++) cam2srgb[3 * r + c] = (float)(t[3 * r + c] / sum);
    }
    lut8.resize(4097);
    for (int i = 0; i <= 4096; i++)
    {
      double x = i / 4096.0;
      double y = x <= 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1 / 2.4) - 0.055;
      lut8[i] = (uint8_t)(y * 255 + 0.5);
    }
    char cmd[2048];
    snprintf(cmd, sizeof(cmd),
             "ffmpeg -loglevel error -y -f rawvideo -pix_fmt rgb24 -s %dx%d -r %d/%d -i - "
             "-c:v libx264 -preset veryfast -crf 20 -pix_fmt yuv420p -movflags +faststart \"%s\"",
             out_w, out_h, fps_num, fps_den, path);
    pipe = popen(cmd, "w");
    if (!pipe) { perror("ffmpeg"); return -1; }
    rgb.resize((size_t)out_w * out_h * 3);
    return 0;
  }

  /* px: Bayer RGGB at `bits` depth; exposure: linear gain on top of (white - black) = 1.0 */
  void frame(const std::vector<uint16_t> &px, int w, int h, int black, int white, float exposure)
  {
    int hw = w / 2, hh = h / 2;
    float range = (float)(white - black);
    for (int oy = 0; oy < out_h; oy++)
    {
      int sy = (int)((long long)oy * hh / out_h);           /* nearest-row unsqueeze */
      const uint16_t *r0 = &px[(size_t)(2 * sy) * w], *r1 = r0 + w;
      uint8_t *o = &rgb[(size_t)oy * out_w * 3];
      for (int ox = 0; ox < out_w; ox++)
      {
        int sx = ox < hw ? ox : hw - 1;
        /* white balance, then clip every channel at the sensor white so blown areas stay neutral */
        float R = std::min((r0[2 * sx] - black) / range * wb[0], 1.0f) * exposure;
        float G = std::min(((r0[2 * sx + 1] + r1[2 * sx]) * 0.5f - black) / range, 1.0f) * exposure;
        float B = std::min((r1[2 * sx + 1] - black) / range * wb[2], 1.0f) * exposure;
        for (int c = 0; c < 3; c++)
        {
          float v = cam2srgb[3 * c] * R + cam2srgb[3 * c + 1] * G + cam2srgb[3 * c + 2] * B;
          int i = (int)(v * 4096);
          o[3 * ox + c] = lut8[i < 0 ? 0 : i > 4096 ? 4096 : i];
        }
      }
    }
    fwrite(rgb.data(), 1, rgb.size(), pipe);
  }

  int close() { return pipe ? pclose(pipe) : 0; }

  /* grey world: scale R and B so the frame's average R, G, B (below clipping) come out equal.
   * The matrix was built for D65-balanced input, so this replaces the D65 multipliers. */
  void auto_wb(const std::vector<uint16_t> &px, int w, int h, int black, int white)
  {
    double sum[3] = { 0, 0, 0 };
    long n = 0;
    float lim = black + 0.9f * (white - black);
    for (int y = 0; y + 1 < h; y += 4)
      for (int x = 0; x + 1 < w; x += 4)
      {
        int r = px[(size_t)y * w + x], g1 = px[(size_t)y * w + x + 1], g2 = px[(size_t)(y + 1) * w + x], b = px[(size_t)(y + 1) * w + x + 1];
        if (r >= lim || g1 >= lim || g2 >= lim || b >= lim) continue;   /* skip clipped cells */
        sum[0] += r - black; sum[1] += (g1 + g2) * 0.5 - black; sum[2] += b - black; n++;
      }
    if (n < 100 || sum[0] <= 0 || sum[2] <= 0) return;
    float r = (float)(sum[1] / sum[0]), b = (float)(sum[1] / sum[2]);
    if (r < 0.25f || r > 8 || b < 0.25f || b > 8) return;   /* implausible: keep D65 */
    /* a frame dominated by one colour fools grey world: stay within ~0.7 EV of daylight */
    wb[0] = std::min(wb[0] * 1.6f, std::max(wb[0] / 1.6f, r));
    wb[2] = std::min(wb[2] * 1.6f, std::max(wb[2] / 1.6f, b));
  }
};

/* RAWI raw_info: pitch +16, frame_size +20, bits_per_pixel +24, black +28, white +32 (14-bit levels in) */
static void set_rawi_depth(uint8_t *ri, int width, int height, int bpp, uint32_t black14, uint32_t white14)
{
  int sh = 14 - bpp;
  wr32(ri + 16, width * bpp / 8);
  wr32(ri + 20, width * bpp / 8 * height);
  wr32(ri + 24, bpp);
  wr32(ri + 28, sh ? (black14 + (1u << (sh - 1))) >> sh : black14);
  wr32(ri + 32, sh ? (white14 + (1u << (sh - 1))) >> sh : white14);
}



/* An MLV take can be split into chunks (X.MLV, X.M00, X.M01, ... on FAT32 cards, 4 GB each).
 * Each chunk starts with its own MLVI header; blocks are read through all of them in order. */
struct mlv_reader
{
  std::vector<std::string> files;
  size_t idx = 0;
  FILE *f = NULL;
  bool chunk_start = false;      /* the next block is the first of a later chunk */

  bool open(const char *path)
  {
    files.push_back(path);
    std::string base = path;
    if (base.size() > 4)
    {
      std::string stem = base.substr(0, base.size() - 2);    /* "X.MLV" -> "X.M" + "00", "X.mlv" -> "X.m" + "00" */
      for (int i = 0; i < 100; i++)
      {
        char ext[8]; snprintf(ext, sizeof(ext), "%02d", i);
        std::string c = stem + ext;
        FILE *t = fopen(c.c_str(), "rb");
        if (!t) break;
        fclose(t);
        files.push_back(c);
      }
    }
    f = fopen(files[0].c_str(), "rb");
    if (files.size() > 1) fprintf(stderr, "%zu chunk files\n", files.size());
    return f != NULL;
  }
  /* next block header; false at the end of the last chunk */
  bool next(uint8_t *h)
  {
    for (;;)
    {
      if (f && fread(h, 1, 16, f) == 16) return true;
      if (f) fclose(f);
      f = NULL;
      if (++idx >= files.size()) return false;
      f = fopen(files[idx].c_str(), "rb");
      if (!f) { perror(files[idx].c_str()); return false; }
      chunk_start = true;
    }
  }
  size_t read(void *p, size_t n) { return f ? fread(p, 1, n, f) : 0; }
  long tell() { return f ? ftell(f) : -1; }
  void skip(long n) { if (f) fseek(f, n, SEEK_CUR); }
  void close() { if (f) fclose(f); f = NULL; }
};


/* Real frame rate from the VIDF timestamps (median interval of the first frames), snapped to the
 * nearest standard rate. 0 if it can't be measured. Catches clips whose header is wrong
 * (M50 x5 takes said 23.976 while the sensor ran at 29.97). */
/* set by measure_fps for timelapse clips (camera "Timelapse" option): seconds between frames */
static double g_timelapse_s = 0;

static void measure_fps(const char *path, uint32_t *num, uint32_t *den)
{
  *num = 0; *den = 1;
  mlv_reader in;
  if (!in.open(path)) return;
  uint8_t h[16];
  std::vector<uint64_t> ts;
  while (ts.size() < 200 && in.next(h))
  {
    uint32_t size = rd32(h + 4);
    if (size < 16) break;
    if (!memcmp(h, "VIDF", 4)) { uint64_t t = 0; for (int i = 7; i >= 0; i--) t = t << 8 | h[8 + i]; ts.push_back(t); }
    in.skip((long)size - 16);
  }
  in.close();
  if (ts.size() < 8) return;
  std::vector<int64_t> d;
  for (size_t i = 1; i < ts.size(); i++) d.push_back((int64_t)(ts[i] - ts[i - 1]));
  std::sort(d.begin(), d.end());
  double us = d[d.size() / 2];
  if (us <= 0) return;
  double fps = 1e6 / us;
  /* frames far apart = timelapse: keep the header's playback rate */
  if (fps < 8) { g_timelapse_s = us / 1e6; return; }
  static const uint32_t std_rates[][2] = { {24000, 1001}, {24, 1}, {25, 1}, {30000, 1001}, {30, 1}, {50, 1}, {60000, 1001}, {60, 1} };
  double best = 1e9;
  for (auto &r : std_rates)
  {
    double e = fabs((double)r[0] / r[1] - fps);
    if (e < best) { best = e; *num = r[0]; *den = r[1]; }
  }
  if (best > 0.5) { *num = (uint32_t)(fps * 1000 + 0.5); *den = 1000; }
}

/* --info: what the clip is, without decoding anything */
static int print_info(const char *path)
{
  mlv_reader in;
  if (!in.open(path)) { perror(path); return 1; }
  uint8_t h[64];
  uint32_t vc = 0, fps_n = 0, fps_d = 1;
  int w = 0, hgt = 0, bpp = 0, black = 0, white = 0, bx = 0, by = 0, frames = 0;
  uint64_t video_bytes = 0, max_frame = 0, fsize = 0;
  uint32_t iso = 0, iso_mode = 0; uint64_t shutter_us = 0;
  char cam[33] = "";
  char info_txt[200] = "";
  for (auto &fn : in.files) { struct stat st; if (!stat(fn.c_str(), &st)) fsize += st.st_size; }
  for (;;)
  {
    if (!in.next(h)) break;
    bool later_chunk_header = in.chunk_start && !memcmp(h, "MLVI", 4);
    in.chunk_start = false;
    uint32_t size = rd32(h + 4);
    if (size < 16) break;
    if (!memcmp(h, "INFO", 4) && !later_chunk_header && !info_txt[0])
    {
        /* ML's clip description (mlv_lite, 2026-12-01): preset, readout, format, ISO */
        size_t n = size - 16 < sizeof(info_txt) - 1 ? size - 16 : sizeof(info_txt) - 1;
        if (in.read((uint8_t *) info_txt, n) != n) break;
        info_txt[n] = 0;
        in.skip((long)(size - 16 - n));
        continue;
    }
    size_t want = size - 16 < 48 ? size - 16 : 48;
    if (in.read(h + 16, want) != want) break;
    in.skip((long)(size - 16 - want));
    if (later_chunk_header) continue;
    if (!memcmp(h, "MLVI", 4)) { vc = h[0x20] | h[0x21] << 8; fps_n = rd32(h + 0x2c); fps_d = rd32(h + 0x30); }
    else if (!memcmp(h, "RAWI", 4)) { w = h[16] | h[17] << 8; hgt = h[18] | h[19] << 8; bpp = rd32(h + 20 + 24); black = rd32(h + 20 + 28); white = rd32(h + 20 + 32); }
    else if (!memcmp(h, "RAWC", 4)) { bx = h[24] + h[25]; by = h[26] + h[27]; }
    else if (!memcmp(h, "IDNT", 4)) { memcpy(cam, h + 16, 32); cam[32] = 0; }
    else if (!memcmp(h, "EXPO", 4) && size >= 40) { iso_mode = rd32(h + 16); iso = rd32(h + 20); shutter_us = rd32(h + 32) | (uint64_t)rd32(h + 36) << 32; }
    else if (!memcmp(h, "VIDF", 4)) { frames++; uint64_t d = size - 32 - rd32(h + 28); video_bytes += d; if (d > max_frame) max_frame = d; }
  }
  in.close();
  double fps = fps_d ? (double)fps_n / fps_d : 0;
  const char *fmt = !(vc & FLAG_M50_CRX) ? "uncompressed" : (vc & FLAG_M50_12) ? "12-bit lossless (CRX)" :
                    (vc & FLAG_M50_PLAIN) ? "lossless compact TEST (CRX)" : "14-bit lossless (CRX)";
  double unc = (double)w * hgt * 14 / 8;
  printf("%s\n", path);
  printf("  camera      %s\n", cam[0] ? cam : "?");
  if (info_txt[0]) printf("  clip        %s\n", info_txt);
  uint32_t mn, md;
  measure_fps(path, &mn, &md);
  double mfps = mn ? (double)mn / md : 0;
  if (mfps > 0 && fps > 0 && fabs(mfps / fps - 1) > 0.03)
  {
    printf("  frames      %d  (header says %.3f fps, the sensor ran at %.3f: using that)\n", frames, fps, mfps);
    fps = mfps;
  }
  printf("  frames      %d  (%.2f fps, %.1f s)\n", frames, fps, fps > 0 ? frames / fps : 0);
  if (g_timelapse_s > 0)
    printf("  timelapse   1 frame every %.1f s: %.0f s of shooting, plays back in %.1f s\n",
           g_timelapse_s, g_timelapse_s * frames, fps > 0 ? frames / fps : 0);
  printf("  size        %dx%d, %d-bit, black %d, white %d\n", w, hgt, bpp, black, white);
  if (bx && by && by != bx) printf("  readout     %dx%d binning/skipping (squeezed: stretch vertically by %.3f)\n", bx, by, (double)by / bx);
  else if (bx && by) printf("  readout     %dx%d binning/skipping\n", bx, by);
  printf("  format      %s\n", fmt);
  if (iso) printf("  exposure    ISO %u%s", iso, iso_mode ? " (auto)" : "");
  else printf("  exposure    ISO unknown (Canon auto in LiveView)");
  if (shutter_us) printf(", shutter 1/%.0f", 1e6 / (double)shutter_us);
  printf("\n");
  if (frames && w)
  {
    double avg = (double)video_bytes / frames;
    printf("  per frame   %.2f MB average, %.2f MB largest", avg / 1e6, max_frame / 1e6);
    if (vc & FLAG_M50_CRX) printf("  (%.0f%% of 14-bit uncompressed)", 100.0 * avg / unc);
    printf("\n  data rate   %.1f MB/s needed at %.2f fps\n", avg * fps / 1e6, fps);
  }
  printf("  file        %.1f MB%s\n", fsize / 1e6, in.files.size() > 1 ? " (all chunks)" : "");
  return 0;
}

int main(int argc, char **argv)
{
  if (argc == 3 && std::string(argv[2]) == "--info") return print_info(argv[1]);
  if (argc < 3)
  {
    fprintf(stderr, "usage: %s in.MLV out.MLV [--frames N] [--no-fix] [--cfa N]\n"
                    "       %s in.MLV --dng OUT_DIR [--frames N] [--no-fix]\n"
                    "       %s in.MLV --preview OUT.mp4 [--exposure EV] [--frames N]  (needs ffmpeg)\n"
                    "       %s in.MLV --info\n"
                    "  Converts an EOS M50 lossless (CRX) MLV to uncompressed MLV, or any M50 MLV\n"
                    "  to a CinemaDNG sequence (one .dng per frame) for DaVinci Resolve.\n"
                    "  Uncompressed clips are passed through with only the zero pixels filled.\n"
                    "  --frames N  only the first N frames\n"
                    "  --no-fix    keep pixels that read exactly 0 (default: fill from same-colour neighbours)\n"
                    "  --cfa N     CRX plane layout (default 1)\n"
                    "  --exposure  preview brightness in stops (default: auto from the first frame)\n"
                    "  --daylight  preview with daylight white balance (default: auto, grey world)\n"
                    "  --no-rowfix keep frames whose colour pattern is one row off (pink) as they are\n"
                    "  --jobs N    N decoders in parallel (MLV: threads, DNG: processes; default: all CPU cores, max 32)\n", argv[0], argv[0], argv[0], argv[0]);
    return 1;
  }
  int cfa = 1, max_frames = -1, fix_zeros = 1, fix_rows = 1;
  long rows_fixed = 0;
  std::vector<uint16_t> prev_px;
  long zero_fixed = 0;
  const char *dng_dir = NULL, *preview_path = NULL;
  float exposure_ev = NAN;
  int daylight_wb = 0;
  int jobs = 0, worker = 0;
  int first_opt = 3;
  if (std::string(argv[2]) == "--dng" || std::string(argv[2]) == "--preview")
  {
    if (argc < 4) { fprintf(stderr, "%s needs an output path\n", argv[2]); return 1; }
    (std::string(argv[2]) == "--dng" ? dng_dir : preview_path) = argv[3];
    first_opt = 4;
  }
  for (int i = first_opt; i < argc; i++)
  {
    std::string a = argv[i];
    if (a == "--cfa" && i + 1 < argc) cfa = atoi(argv[++i]);
    else if (a == "--frames" && i + 1 < argc) max_frames = atoi(argv[++i]);
    else if (a == "--no-fix") fix_zeros = 0;
    else if (a == "--no-rowfix") fix_rows = 0;
    else if (a == "--exposure" && i + 1 < argc) exposure_ev = (float)atof(argv[++i]);
    else if (a == "--daylight") daylight_wb = 1;
    else if (a == "--jobs" && i + 1 < argc) jobs = atoi(argv[++i]);
    else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 1; }
  }

  /* MLV output: frames are decoded by threads in batches, written in order */
  int threads = 1;
  if (!dng_dir && !preview_path)
  {
    long n = jobs > 0 ? jobs : sysconf(_SC_NPROCESSORS_ONLN);
    threads = n < 1 ? 1 : n > 32 ? 32 : (int)n;
  }
  /* DNG export: every frame is its own file, so N processes each take every Nth frame */
  if (!dng_dir) jobs = 1;
  else if (jobs <= 0) { long n = sysconf(_SC_NPROCESSORS_ONLN); jobs = n < 1 ? 1 : n > 32 ? 32 : (int)n; }
  if (jobs > 1)
  {
    mkdir(dng_dir, 0755);
    std::vector<pid_t> kids;
    for (int k = 0; k < jobs; k++)
    {
      pid_t p = fork();
      if (p == 0) { worker = k; goto run; }
      if (p < 0) { perror("fork"); jobs = k; break; }
      kids.push_back(p);
    }
    int worst = 0;
    for (pid_t p : kids)
    {
      int st = 0;
      waitpid(p, &st, 0);
      int rc = WIFEXITED(st) ? WEXITSTATUS(st) : 3;
      if (rc > worst) worst = rc;
    }
    fprintf(stderr, "done (%d processes)%s\n", jobs, worst ? ", with errors (see above)" : "");
    return worst;
  }
run:
  mlv_reader in;
  if (!in.open(argv[1])) { perror(argv[1]); return 1; }
  long vidf_idx = 0;

  int width = 0, height = 0, bpp = 14, out_bpp = 14, plain_shift = -1;
  int frames = 0, errors = 0, rounded = 0;
  std::vector<uint16_t> px;
  long rawi_pos = -1;
  uint32_t rawi_black14 = 0, rawi_white14 = 0;
  size_t sizeof_rawi = 0;
  uint32_t video_class = 0;
  std::vector<uint8_t> blk, tmp, packed;
  FILE *out = NULL;
  std::string dng_base;
  dng_info dng = { 0, 0, 14, 0, 0, 1, 1, 24000, 1001, 0, "" };
  if (dng_dir)
  {
    mkdir(dng_dir, 0755);
    std::string b = argv[1];
    size_t sl = b.find_last_of('/'); if (sl != std::string::npos) b = b.substr(sl + 1);
    size_t dot = b.find_last_of('.'); if (dot != std::string::npos) b = b.substr(0, dot);
    dng_base = std::string(dng_dir) + "/" + b;
    dng.reel = b;
  }
  else if (!preview_path)
  {
    out = fopen(argv[2], "w+b");
    if (!out) { perror(argv[2]); return 1; }
  }
  preview_writer pw;
  float preview_gain = 1;
  uint32_t raw_black = 0, raw_white = 0;
  auto emit_dng = [&](int bits, int black, int white) {
    if (preview_path)
    {
      if (!pw.pipe)
      {
        if (pw.open(preview_path, width, height, dng.scale_num, dng.scale_den, dng.fps_num, dng.fps_den)) { errors++; return; }
        if (!daylight_wb) pw.auto_wb(px, width, height, black, white);
        if (std::isnan(exposure_ev))
        {
          /* auto, from the first frame's green: median to 18 % grey, but keep the 99th percentile
           * below white; 1x .. 16x, fixed for the whole clip so it does not pump */
          std::vector<uint16_t> g;
          for (int y = 0; y + 1 < height; y += 8) for (int x = 1; x < width; x += 8) g.push_back(px[(size_t)y * width + x]);
          std::sort(g.begin(), g.end());
          float med = ((float)g[g.size() / 2] - black) / (float)(white - black);
          float p99 = ((float)g[g.size() * 99 / 100] - black) / (float)(white - black);
          float gain = med > 0 ? 0.18f / med : 4.0f;
          if (p99 > 0) gain = std::min(gain, 0.95f / p99);
          preview_gain = std::min(16.0f, std::max(1.0f, gain));
          fprintf(stderr, "preview exposure: +%.1f EV (auto)\n", log2f(preview_gain));
        }
        else preview_gain = exp2f(exposure_ev);
      }
      pw.frame(px, width, height, black, white, preview_gain);
      return;
    }
    char fn[1024];
    dng.width = width; dng.height = height; dng.bits = bits; dng.black = black; dng.white = white;
    dng.frame_index = frames;
    snprintf(fn, sizeof(fn), "%s_%06d.dng", dng_base.c_str(), frames);
    if (write_dng(fn, px, dng)) errors++;
  };

  /* threaded MLV output: CRX frames wait here, decoded in parallel, written in file order */
  std::vector<std::vector<uint8_t>> batch;
  auto flush = [&]() {
    if (batch.empty()) return;
    size_t n = batch.size();
    std::vector<std::vector<uint8_t>> outb(n);
    std::vector<int> rc(n, 0);
    std::vector<long> zf(n, 0);
    std::vector<char> slip(n, 0);
    std::atomic<size_t> next(0);
    auto work = [&]() {
      std::vector<uint16_t> tpx;
      std::vector<uint8_t> ttmp, tpacked;
      for (size_t i; (i = next++) < n;)
      {
        std::vector<uint8_t> &b = batch[i];
        uint32_t space = rd32(b.data() + 28);
        int r = crx_decode_frame(b.data() + 32 + space, b.size() - 32 - space, width, height, cfa, tpx, ttmp);
        rc[i] = r;
        if (r) continue;
        int maxv = (1 << out_bpp) - 1;
        bool shift = !(video_class & (FLAG_M50_12 | FLAG_M50_PLAIN));
        for (auto &v : tpx) { int s = shift ? ((int)v + 2) >> 2 : (int)v; v = s > maxv ? maxv : s; }
        if (fix_rows) slip[i] = fix_row_slips(tpx, width, height, std::vector<uint16_t>()) > 0;
        if (fix_zeros) zf[i] = fix_zero_pixels(tpx, width, height);
        pack_bits(tpx, out_bpp, tpacked);
        std::vector<uint8_t> &nb = outb[i];
        nb.resize(32 + tpacked.size());
        memcpy(nb.data(), b.data(), 32);
        wr32(nb.data() + 4, (uint32_t)nb.size());
        wr32(nb.data() + 28, 0);                          /* frameSpace */
        memcpy(nb.data() + 32, tpacked.data(), tpacked.size());
      }
    };
    std::vector<std::thread> pool;
    int nt = (int)std::min<size_t>(threads, n);
    for (int t = 1; t < nt; t++) pool.emplace_back(work);
    work();
    for (auto &t : pool) t.join();
    for (size_t i = 0; i < n; i++)
    {
      uint32_t fno = rd32(batch[i].data() + 16);
      if (rc[i] == -10)
      {
        if (!rounded++)
          fprintf(stderr, "frame %u: 'rounded bits' frame from an older M50 build; these can't be decoded yet,"
                          " skipping them (re-record with the current build)\n", fno);
        errors++; frames--;
      }
      else if (rc[i]) { fprintf(stderr, "frame %u: decode error %d, skipped\n", fno, rc[i]); errors++; frames--; }
      else { fwrite(outb[i].data(), 1, outb[i].size(), out); zero_fixed += zf[i]; rows_fixed += slip[i]; }
    }
    batch.clear();
  };

  for (;;)
  {
    uint8_t h[16];
    if (!in.next(h)) break;
    if (!batch.empty() && memcmp(h, "VIDF", 4)) flush();   /* keep every other block in file order */
    bool later_chunk_header = in.chunk_start && !memcmp(h, "MLVI", 4);
    in.chunk_start = false;
    uint32_t size = rd32(h + 4);
    if (size < 16) { fprintf(stderr, "bad block size\n"); break; }
    if (jobs > 1 && !memcmp(h, "VIDF", 4))
    {
      /* another process's frame (or past --frames): skip it without reading */
      if (max_frames >= 0 && frames >= max_frames) { in.skip(size - 16); continue; }
      if (vidf_idx++ % jobs != worker) { in.skip(size - 16); frames++; continue; }
    }
    blk.resize(size);
    memcpy(blk.data(), h, 16);
    if (in.read(blk.data() + 16, size - 16) != size - 16) { fprintf(stderr, "truncated block\n"); break; }
    if (later_chunk_header) continue;   /* one output file: keep only the first chunk's MLVI */
    std::string type((char *)h, 4);

    if (type == "VIDF")
    {
      /* damaged files: frame data must fit in the block, and the size must be known */
      uint64_t space = size >= 32 ? rd32(blk.data() + 28) : 0;
      if (size < 32 || 32 + space > size || !width || !height)
      {
        fprintf(stderr, "frame block at %ld: bad header or no RAWI yet, skipped\n", in.tell() - (long)size);
        errors++;
        continue;
      }
    }

    if (type == "MLVI")
    {
      video_class = blk[0x20] | blk[0x21] << 8;
      if (rd32(blk.data() + 0x2c) && rd32(blk.data() + 0x30)) { dng.fps_num = rd32(blk.data() + 0x2c); dng.fps_den = rd32(blk.data() + 0x30); }
      {
        uint32_t mn, md;
        measure_fps(argv[1], &mn, &md);
        if (mn && fabs(((double)mn / md) / ((double)dng.fps_num / dng.fps_den) - 1) > 0.03)
        {
          fprintf(stderr, "header says %.3f fps but the frames are %.3f fps apart: using %.3f\n",
                  (double)dng.fps_num / dng.fps_den, (double)mn / md, (double)mn / md);
          dng.fps_num = mn; dng.fps_den = md;
          wr32(blk.data() + 0x2c, mn); wr32(blk.data() + 0x30, md);
        }
      }
      if (!(video_class & FLAG_M50_CRX))
        fprintf(stderr, "note: %s is uncompressed (videoClass 0x%x)%s\n", argv[1], video_class,
                fix_zeros ? ", only filling zero pixels" : ", copying frames as they are");
      uint16_t vc = video_class & ~(FLAG_M50_CRX | FLAG_M50_12 | FLAG_M50_PLAIN | FLAG_LJ92);
      blk[0x20] = vc; blk[0x21] = vc >> 8;
    }
    else if (type == "RAWC" && size >= 32)
    {
      /* binning + skipping per direction -> DNG DefaultScale (vertical stretch for Open Gate) */
      int ax = blk[24] + blk[25], ay = blk[26] + blk[27];
      if (ax > 0 && ay > 0) { dng.scale_num = ay; dng.scale_den = ax; }
    }
    else if (type == "EXPO" && size >= 40)
    {
      dng.iso = rd32(blk.data() + 20);
      dng.shutter_us = rd32(blk.data() + 32) | (uint64_t)rd32(blk.data() + 36) << 32;
    }
    else if (type == "RAWI")
    {
      width = blk[16] | blk[17] << 8;
      height = blk[18] | blk[19] << 8;
      /* raw_info: api_version, buffer, height, width, pitch, frame_size, bits_per_pixel, ... */
      uint8_t *ri = blk.data() + 20;
      bpp = rd32(ri + 24);
      raw_black = rd32(ri + 28);
      raw_white = rd32(ri + 32);
      if (video_class & FLAG_M50_CRX)
      {
        /* 12-bit lossless stays 12-bit (MLV App reads it), 14-bit stays 14-bit; compact (test) clips
         * get their depth from the first frame's data, so RAWI is patched again there */
        out_bpp = (video_class & FLAG_M50_12) ? 12 : 14;
        rawi_pos = out ? ftell(out) : -1;
        sizeof_rawi = size;
        rawi_black14 = rd32(ri + 28);
        rawi_white14 = rd32(ri + 32);
        set_rawi_depth(ri, width, height, out_bpp, rawi_black14, rawi_white14);
      }
    }
    else if (type == "VIDF" && (video_class & FLAG_M50_CRX))
    {
      if (max_frames >= 0 && frames >= max_frames) continue;
      if (threads > 1 && out && !getenv("MLVCRX_DUMP") && !((video_class & FLAG_M50_PLAIN) && plain_shift < 0))
      {
        batch.push_back(blk);
        frames++;
        if (frames % 50 == 0) fprintf(stderr, "\r%d frames", frames);
        if ((int)batch.size() >= 2 * threads) flush();
        continue;
      }
      uint32_t space = rd32(blk.data() + 28);
      const uint8_t *data = blk.data() + 32 + space;
      size_t data_size = size - 32 - space;
      int r = crx_decode_frame(data, data_size, width, height, cfa, px, tmp);
      if (r == -10)
      {
        if (!rounded++)
          fprintf(stderr, "frame %u: 'rounded bits' frame from an older M50 build; these can't be decoded yet,"
                          " skipping them (re-record with the current build)\n", rd32(blk.data() + 16));
        errors++;
        continue;
      }
      if (r)
      {
        fprintf(stderr, "frame %u: decode error %d, skipped\n", rd32(blk.data() + 16), r);
        errors++;
        continue;
      }
      if (getenv("MLVCRX_DUMP"))
      {
        char fn[256]; snprintf(fn, sizeof(fn), "%s.%u.u16", getenv("MLVCRX_DUMP"), rd32(blk.data() + 16));
        FILE *d = fopen(fn, "wb"); fwrite(px.data(), 2, px.size(), d); fclose(d);
      }
      if ((video_class & FLAG_M50_PLAIN) && plain_shift < 0)
      {
        /* compact test mode: samples are plain 10, 12 or 14-bit pixels; tell from the black level */
        plain_shift = crx_m50_guess_shift(px.data(), (int)px.size());
        out_bpp = 14 - plain_shift;
        fprintf(stderr, "compact clip: samples look %d-bit, writing %d-bit\n", out_bpp, out_bpp);
        if (out && rawi_pos >= 0 && sizeof_rawi >= 56)
        {
          /* rewrite the RAWI block already written with the right depth and levels */
          long here = ftell(out);
          std::vector<uint8_t> rb(sizeof_rawi);
          fseek(out, rawi_pos, SEEK_SET);
          if (fread(rb.data(), 1, rb.size(), out) == rb.size())
          {
            set_rawi_depth(rb.data() + 20, width, height, out_bpp, rawi_black14, rawi_white14);
            fseek(out, rawi_pos, SEEK_SET);
            fwrite(rb.data(), 1, rb.size(), out);
          }
          fseek(out, here, SEEK_SET);
        }
      }
      for (auto &v : px)
      {
        int s = (video_class & FLAG_M50_12) ? (int)v : (video_class & FLAG_M50_PLAIN) ? (int)v : ((int)v + 2) >> 2;
        int maxv = (1 << out_bpp) - 1;
        v = s > maxv ? maxv : s;
      }
      if (fix_rows)
      {
        rows_fixed += fix_row_slips(px, width, height, prev_px) > 0;
        if (jobs == 1) prev_px = px;
      }
      if (fix_zeros) zero_fixed += fix_zero_pixels(px, width, height);
      if (dng_dir || preview_path)
      {
        int sh = 14 - out_bpp;
        emit_dng(out_bpp, sh ? (rawi_black14 + (1u << (sh - 1))) >> sh : rawi_black14,
                          sh ? (rawi_white14 + (1u << (sh - 1))) >> sh : rawi_white14);
      }
      else
      {
        pack_bits(px, out_bpp, packed);
        std::vector<uint8_t> nb(32 + packed.size());
        memcpy(nb.data(), blk.data(), 32);
        wr32(nb.data() + 4, (uint32_t)nb.size());
        wr32(nb.data() + 28, 0);                          /* frameSpace */
        memcpy(nb.data() + 32, packed.data(), packed.size());
        fwrite(nb.data(), 1, nb.size(), out);
      }
      frames++;
      if (frames % 50 == 0 && worker == 0) fprintf(stderr, "\r%d frames", frames);
      continue;
    }
    else if (type == "VIDF" && (fix_zeros || fix_rows || dng_dir || preview_path) && bpp >= 8 && bpp <= 16)
    {
      /* uncompressed clip: unpack, fill zero pixels, repack at the same bit depth */
      if (max_frames >= 0 && frames >= max_frames) continue;
      uint32_t space = rd32(blk.data() + 28);
      size_t need = (size_t)width * height * bpp / 8;
      if ((uint64_t)size < 32 + (uint64_t)space + need) { fprintf(stderr, "frame %u: short, copied as is\n", rd32(blk.data() + 16)); errors++; }
      else
      {
        unpack_bits(blk.data() + 32 + space, (size_t)width * height, bpp, px);
        if (fix_rows)
        {
          long m = fix_row_slips(px, width, height, prev_px);
          if (m && !rows_fixed++)
            fprintf(stderr, "frame %u: colour pattern one row off from some row down (pink), moved back;"
                            " the clip may have more (--no-rowfix keeps them)\n", rd32(blk.data() + 16));
          if (jobs == 1) prev_px = px;
        }
        if (fix_zeros) zero_fixed += fix_zero_pixels(px, width, height);
        if (dng_dir || preview_path)
          emit_dng(bpp, raw_black, raw_white);
        else
        {
          pack_bits(px, bpp, packed);
          memcpy(blk.data() + 32 + space, packed.data(), packed.size());
        }
      }
      frames++;
      if (frames % 50 == 0 && worker == 0) fprintf(stderr, "\r%d frames", frames);
    }
    if (out) fwrite(blk.data(), 1, blk.size(), out);
  }
  flush();
  if (jobs > 1)
  {
    if (errors || worker == 0) fprintf(stderr, "\r[process %d/%d] %d errors, %ld zero pixels filled\n", worker + 1, jobs, errors, zero_fixed);
  }
  else fprintf(stderr, "\r%d frames converted, %d errors (%d rounded-bits frames skipped), %ld zero pixels filled%s\n", frames, errors, rounded, zero_fixed,
               rows_fixed ? (", " + std::to_string(rows_fixed) + " frames with pink parts moved back one row").c_str() : "");
  if (jobs > 1 && rows_fixed) fprintf(stderr, "[process %d] %ld frames with pink parts moved back one row\n", worker + 1, rows_fixed);
  in.close();
  if (out) fclose(out);
  if (pw.pipe && pw.close()) { fprintf(stderr, "ffmpeg failed\n"); errors++; }
  return errors ? 2 : 0;
}
