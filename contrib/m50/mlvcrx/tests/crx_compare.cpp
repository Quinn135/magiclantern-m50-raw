// Compare the camera decoder (modules/raw_video/mlv_play/crx_m50.c) with LibRaw on every
// frame of an M50 lossless MLV: pixels must match exactly. Also prints decode speed.
// compare crx_m50.c (C port) with LibRaw on every frame of an M50 CRX MLV
extern "C" {
#include "crx_m50.h"
}
#include "../crx_libraw.cpp"
#include <chrono>
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t be(const uint8_t *p, int n) { uint32_t r = 0; for (int i = 0; i < n; i++) r = r << 8 | p[i]; return r; }
static int libraw_decode(const uint8_t *frame, size_t fs, int w, int h, std::vector<uint16_t> &out)
{
  const uint8_t *p = frame + 12; uint32_t cs[4]; int n = 0;
  while (n < 4 && be(p, 2) == 0xFF02) { cs[n++] = be(p + 4, 4); p += 12; while (be(p, 2) == 0xFF03) p += 4 + be(p + 2, 2); }
  int hs = p - frame; size_t tot = hs; for (int i = 0; i < 4; i++) tot += cs[i];
  std::vector<uint8_t> tmp(tot); memcpy(tmp.data(), frame, hs); size_t s = (hs + 63) & ~63, d = hs;
  for (int i = 0; i < 4; i++) { memcpy(tmp.data() + d, frame + s, cs[i]); s += (cs[i] + 63) & ~63; d += cs[i]; }
  LibRaw_abstract_datastream st; st.data = tmp.data(); st.size = tmp.size();
  crx_data_header_t hd; memset(&hd, 0, sizeof hd); hd.version = 0x100; hd.f_width = hd.tileWidth = w / 2; hd.f_height = hd.tileHeight = h / 2;
  hd.nBits = 16; hd.nPlanes = 4; hd.cfaLayout = 1; hd.mdatHdrSize = hs; hd.medianBits = 16;
  out.assign((size_t)w * h, 0); CrxImage img; memset(&img, 0, sizeof img); img.input = &st;
  if (crxSetupImageData(&hd, &img, (int16_t *)out.data(), 0, tmp.size(), tmp.data(), hs)) return -1;
  LibRaw lr; for (int pl = 0; pl < 4; pl++) if (lr.crxDecodePlane(&img, pl)) return -2;
  crxFreeImageData(&img); return 0;
}
int main(int argc, char **argv)
{
  FILE *f = fopen(argv[1], "rb"); int w = 0, h = 0, fr = 0, bad = 0; double tc = 0, tl = 0;
  std::vector<uint8_t> blk; std::vector<uint16_t> a, b; std::vector<int32_t> work;
  for (;;) {
    uint8_t hd[16]; if (fread(hd, 1, 16, f) != 16) break; uint32_t sz = rd32(hd + 4); blk.resize(sz); memcpy(blk.data(), hd, 16);
    if (fread(blk.data() + 16, 1, sz - 16, f) != sz - 16) break;
    if (!memcmp(hd, "RAWI", 4)) { w = blk[16] | blk[17] << 8; h = blk[18] | blk[19] << 8; work.resize(CRX_M50_WORK_WORDS(w)); a.resize((size_t)w * h); }
    if (!memcmp(hd, "VIDF", 4)) {
      uint32_t sp = rd32(blk.data() + 28); const uint8_t *d = blk.data() + 32 + sp; size_t ds = sz - 32 - sp;
      auto t0 = std::chrono::steady_clock::now();
      int r1 = crx_m50_decode(d, ds, w, h, a.data(), 0, work.data());
      auto t1 = std::chrono::steady_clock::now();
      int r2 = libraw_decode(d, ds, w, h, b);
      auto t2 = std::chrono::steady_clock::now();
      tc += std::chrono::duration<double>(t1 - t0).count(); tl += std::chrono::duration<double>(t2 - t1).count();
      size_t diff = 0; for (size_t i = 0; i < a.size(); i++) diff += a[i] != b[i];
      if (r1 || r2 || diff) { if (bad < 5) printf("frame %d: c=%d libraw=%d diff=%zu\n", fr, r1, r2, diff); bad++; }
      fr++;
    }
  }
  printf("%s: %d frames, %d mismatched, C port %.1f ms/frame, LibRaw %.1f ms/frame\n", argv[1], fr, bad, tc * 1000 / fr, tl * 1000 / fr);
}
