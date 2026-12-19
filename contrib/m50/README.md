# Magic Lantern RAW video on the Canon EOS M50 (firmware 1.1.0)

> **EXPERIMENTAL — for developers only.** This is active reverse-engineering
> work. It has hung the camera during testing (a battery pull recovers it).
> There are no ready-to-flash builds. Use it at your own risk.

This branch adds RAW video recording to the Canon EOS M50 on top of
[magiclantern_simplified](https://github.com/reticulatedpines/magiclantern_simplified).
Before this work, the M50 had no RAW video in Magic Lantern.

## What works

- **Continuous MLV RAW** via `mlv_lite` at 10, 12 and 14-bit, using the M50's
  hardware DMA pack unit for 10/12-bit.
- **1920x1080 at 23.976 fps.**
- **Open Gate (3:2 photo-mode sensor readout), 2008x800 at a true 24 fps**:
  32 s / 778 frames with no dropped frames in testing at 10-bit.
- **Correct exposure at 24 fps in photo mode**, done by patching Canon's own
  frame-length table so Canon programs the sensor itself.
- **Shutter-angle control** (90° / 180° / 270° measured 1:2:3).
- Autofocus keeps working during recording.
- **Lossless RAW (Canon CRX)** in photo mode / Open Gate: 12-bit lossless at
  35-47 % (three takes, 0.62-0.83 bytes per pixel) and 14-bit lossless at about
  64 % (one frame) of the uncompressed 14-bit size.
  Convert on the PC with `contrib/m50/mlvcrx` (LibRaw's CRX decoder), or play
  back on the camera with `mlv_play` (`modules/raw_video/mlv_play/crx_m50.c`).
- `mlvcrx` also exports any M50 clip as **CinemaDNG** for DaVinci Resolve (M50 colour
  matrix, levels, frame rate, Open Gate stretch via DefaultScale) and makes quick
  **H.264 previews** (`--preview`).
- `mlv_play` plays 10/12/14-bit and lossless clips on the camera, un-squeezing Open
  Gate from the clip's RAWC block.
- The dark "zero" pixels of the M50's LiveView raw (about 300-500 per frame) are
  filled by `mlvcrx`, for lossless and uncompressed clips alike.

## New, being tested (2026-11-29/30)

- **Photo-mode frame rates 12 to 59.94 fps**, including real 60p RAW at 1x.
- **Recording frame outline** on Canon's LiveView, and a status banner (what will be
  recorded, exposure room, card time).
- **ISO from ML**: sensor analog gain ~ISO 100-6400 without Canon's UI and without
  LiveView flashing (Canon's gain table is patched), plus an ML auto ISO that never
  changes mid-take.
- **Dual ISO** (two gains in one frame, ~3 stops more range) with a PC merge tool.
- **On-screen panel**: M.Fn opens buttons for preset, fps, ISO, format, timelapse, frame.
- **Timelapse** (1 frame per 0.5-60 s) and quick-setup presets.
- Two firmware patch pages (was one), with a boot-memory check (`memcheck.sh`).

Shooting guide: `SHOOTING.md`. Test list: `TESTING.md`. Firmware notes: `RE-NOTES.md`.
Change logs: `CHANGES-*.md`.

## In progress

- Lossless in movie mode (1080p): behind a TEST menu option, not yet tried on
  the camera. Before, it always recorded 0 frames.
- 1:1 crop recording: Canon's movie 4K mode (4368x2202, 1:1) and photo-mode x5
  zoom (SensorMode 13). Both should work with the generic code, but are not yet
  tested on the camera. See `TESTING.md`.
- Taller Open Gate readouts (full sensor height), by editing Canon's
  sensor-mode tables through the MMU.
- Card-speed headroom: the M50 writes about 59 MB/s, close to its ~63 MB/s limit.

## How it was done

The camera ROM was analysed in Ghidra to find:

- Canon's DMA memory-to-memory copy path (`MemoryToMemoryEsub5`), which became
  `platform/M50.110/edmac-d8.c` and the matching stubs.
- The LiveView frame-ready hooks (`EvfState` / `evfReadOutDoneInterrupt`).
- The sensor timing and frame-length tables that control fps and exposure.

The Ghidra helper scripts used for this are in `contrib/m50/ghidra_scripts/`.
The work was done together with Claude (Anthropic's AI assistant).

**No Canon firmware or ROM data is included in this repository.** You need
your own ROM dump from your own camera to reproduce the analysis.

## Where the changes are

| Area | Files |
|---|---|
| M50 platform port | `platform/M50.110/*` (stubs, consts, features, `edmac-d8.c`) |
| RAW pipeline | `src/raw.c`, `src/raw.h`, `src/chdk-dng.c`, `src/edmac-memcpy.c` |
| FPS / timing | `src/fps-engio.c`, `src/state-object.c` |
| Recording | `modules/raw_video/mlv_lite/mlv_lite.c`, `modules/silent/lossless.*` |
| Bring-up tools | `modules/rawdump/` (one-shot LiveView RAW frame dump) |
| Lossless decode | `contrib/m50/mlvcrx/` (PC), `modules/raw_video/mlv_play/crx_m50.c` (camera) |
| Card setup | `contrib/m50/make_*.sh` (boot flag script card, bootable ML card) |

## Building

Build the same way as upstream magiclantern_simplified for the `M50.110`
platform (`make -C platform/M50.110`).

The platform build makes the modules only once. After changing module code
(mlv_lite, mlv_play, lossless.c), delete the stamp files first, or the zip
quietly ships the old `.mo` files:

```bash
rm -f modules/build/default_modules_complete platform/M50.110/build/platform_modules_complete
make -C platform/M50.110
```

Copy `autoexec.bin` and all of `ML/modules/` from `build/magiclantern.zip` to the
card together: modules must match the `M50_110.sym` of the same build.
`contrib/m50/card.sh` does that and the other card chores, finding the card by
filesystem UUID:

```bash
contrib/m50/card.sh update          # latest build -> ML card, verified; settings and DCIM untouched
contrib/m50/card.sh doctor          # before a shoot: build current? risky TEST settings?
contrib/m50/card.sh after           # report, clip list, import (Dual ISO merged), eject
contrib/m50/card.sh import [--dng]  # previews (+ CinemaDNG) of the card's clips onto the drive "thin" (m50-previews, m50-dng)
contrib/m50/card.sh check [N]       # newest N clips: one whole picture per frame? (repeats, dark edges, jitter)
contrib/m50/card.sh eject           # unmount + power off, even with a file manager window open
```

PC tools: `report.py` (what happened in a session), `rawstats.py` (stops between clips),
`dualiso.py` (Dual ISO merge), `dualiso_probe.py`, `framecheck.py`, `ogi_diff.py` (compare two
sensor info dumps), `ptc.py` (how many pixels a readout bins, from static clips), `doctor.py`, `memcheck.sh`,
`mlvcrx/` (CRX decode, CinemaDNG). Self-tests: `tests/run_all.sh [sample.MLV]`.

## License

GPL, the same as Magic Lantern. Original Magic Lantern code is © its
respective authors.
