# mlvcrx: EOS M50 lossless MLV converter

On the M50, mlv_lite's lossless modes ("14-bit lossless", "12-bit lossless") compress
each frame with Canon's own CRX encoder, the same compression as CR3 photos. Those
frames are 36-65 % smaller than uncompressed 14-bit (12-bit lossless measured at
35-47 % of the uncompressed size, 14-bit lossless at about 64 %), so higher resolutions and bit
depths fit within the card's write speed. No MLV tool (MLV App, mlv_dump, ...)
understands CRX frames, so `mlvcrx` converts such a clip into a normal uncompressed
MLV (14-bit, or 12-bit for 12-bit lossless clips).

It also fills the pixels that the M50's LiveView raw reads as exactly 0 (the dark
specks, ~300-500 per frame) from same-colour neighbours. That fix is also applied to
uncompressed 10/12/14-bit clips. Every other pixel stays bit-identical.

## Build

```bash
make
```

Only needs a C++17 compiler (`g++`). The decoder is LibRaw's CRX code
(`crx_libraw.cpp`, LibRaw 0.21.2, LGPL 2.1 / CDDL), unchanged except for its include.

## Use

What a clip is (resolution, bit depth, format, fps, average frame size, and the
MB/s it needs, to compare with the card's ~60 MB/s):

```bash
./mlvcrx /path/to/M28-1404.MLV --info
```

One clip:

```bash
./mlvcrx /path/to/M28-1404.MLV ~/Videos/M28-1404.MLV
```

A whole folder, for example the card's `DCIM/100CANON`. It never touches the
originals, skips empty takes, and skips clips already converted:

```bash
./convert_all.sh /run/media/$USER/EOS_DIGITAL/DCIM/100CANON ~/Videos/m50-converted
```

Takes split into chunks (`X.MLV`, `X.M00`, `X.M01`, ... on a FAT32 card, 4 GB each)
are read as one take when you pass the `.MLV`.

Options: `--frames N` converts only the first N frames, `--no-fix` leaves the zero
pixels alone, `--no-rowfix` keeps pink frames as they are, `--jobs N` sets how many cores
decode (default: all), and `--cfa N` sets the CRX plane layout (default 1).

**Pink frames** (4K movie slowed to 12 / 15 fps): the sensor sometimes slips one row, from the top
or partway down a frame, which flips the colour pattern there (pink after white balance). mlvcrx
finds those parts and moves them back one row; normal clips come out unchanged.

### Straight to DaVinci Resolve (CinemaDNG)

`--dng` writes one uncompressed DNG per frame instead of an MLV. It works for every
M50 clip, lossless or not:

```bash
./mlvcrx /path/to/M28-1404.MLV --dng ~/Videos/M28-1404
./convert_all.sh /run/media/$USER/EOS_DIGITAL/DCIM/100CANON ~/Videos/m50-dng --dng
```

In Resolve, open the Media page, find the clip's folder, and drag it into the media
pool. A DNG sequence shows up as one clip with raw controls on the Color page
(Camera Raw: white balance, exposure, and so on). Each DNG carries:

- the M50 colour matrix (the one ML and LibRaw use), with a daylight (D65) as-shot
  white balance. The M50's MLV white-balance block holds no usable gains in auto WB,
  so set white balance in Resolve.
- black and white level at the clip's real bit depth (10, 12 or 14-bit).
- `DefaultScale` for squeezed footage (1 x 1.667 for Open Gate). LibRaw-based
  tools stretch it automatically. If Resolve shows Open Gate squashed, set the
  clip's Pixel Aspect Ratio (Clip Attributes) or scale Y by 1.667 in the Inspector.
- the frame rate (CinemaDNG `FrameRate`, e.g. 23.976).

### Quick previews

`--preview out.mp4` writes a half-resolution H.264 preview of any M50 clip
(needs `ffmpeg`): superpixel debayer, the M50 matrix, sRGB gamma, Open Gate
un-squeezed. White balance (grey world) and exposure are picked once from the first
frame, so they do not pump. `--daylight` uses daylight white balance instead, and
`--exposure EV` sets the brightness by hand. With `--daylight`, colour matches
LibRaw's rendering of the same frame. It is for skimming takes, not grading.

```bash
./convert_all.sh /run/media/$USER/EOS_DIGITAL/DCIM/100CANON ~/Videos/m50-previews --preview
```

The DNG output was checked with exiftool and LibRaw (through ImageMagick): it reads RGGB, the matrix,
and the levels, and develops Open Gate frames already un-squeezed (2008x804 to
2008x1340).

Then open the converted `.MLV` in MLV App. Export CinemaDNG for DaVinci Resolve, and
turn on **Bad pixel fix** if any specks remain. Open Gate (photo mode LV) footage is
read 1 line in 5, so it is squeezed 5:3 vertically: stretch it 1.67x vertically in
MLV App or in Resolve.

## Tests

```bash
make test CLIP=/path/to/M50/lossless.MLV
```

This checks three things:

- the camera decoder (`modules/raw_video/mlv_play/crx_m50.c`) matches LibRaw pixel
  for pixel on every frame;
- 2000 damaged copies of a frame (bit flips, garbage, truncation, header damage) run
  under AddressSanitizer / UBSan;
- `tests/cli_test.sh` exercises `--info`, MLV output, `--dng` (tags via exiftool,
  decoding via ImageMagick/LibRaw) and `--preview`.

On 2026-11-28 this passed on 470 frames from three clips, including ~280k run-mode
symbols, and on 60,000 fuzzed frames. The fuzzer found one overflowing bounds check,
since fixed.

## Which clips decode

| MLV videoClass | Camera setting | Samples | Result |
|---|---|---|---|
| `0x1001` | 14-bit lossless | pixel << 2 | exact 14-bit |
| `0x3001` | 12-bit lossless | pixel >> 2 | exact 12-bit, written as 12-bit |
| `0x5001` | Lossless compact (TEST) | probably pixel >> 4 | depth detected from the black level, written at that depth (likely 10-bit) |

Builds before 2026-11-28 night set Canon's "rounded bits" option from the 2nd frame
of a 14-bit take. LibRaw's rounded decoder loses sync on those frames after about one
line, so `mlvcrx` reports and skips them. Current builds always record with rounding
off.

Notes for whoever picks this up (M28-1837, field 1, rounding mask 1). Samples are
`pixel << 2`, so a correct rounded decode is never 2 mod 4, which makes a per-pixel
check:

- Row 0 (`crxDecodeTopLineRounded`) decodes correctly except its last pixel: LibRaw
  never sets that pixel's prediction (`lineBuf1[1] = lineBuf1[0]`, as the
  non-rounded top line does). Setting it fixes the pixel.
- Rows 1+ go wrong within the first 2-80 pixels of each plane. On this noisy data run
  mode never triggers, so the difference is inside the per-pixel L1 symbol. Variants
  of the K-parameter update (raw, halved, rounded neighbour delta) and of the
  residual reconstruction did not fix it. The first failure in plane 1 (row 1,
  column 25) does not depend on the K rule.
- Whatever the camera's rounded mode does, Canon never uses it on the M50 (it writes
  field 0), so there is no reference decoder to compare against.

## Frame layout (for reference)

From `modules/silent/lossless.c`: a CRX header (FF01 tile, 4 x (FF02 plane + FF03
subband), 108 bytes) padded to 64 bytes, then each of the 4 planes (size = FF02
compSize) padded to 64 bytes. There is 1 tile, 4 planes (one per Bayer position,
`cfaLayout` 1), 16-bit samples, no wavelet levels, CRX header version 0x100.
