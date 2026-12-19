# Shooting RAW on the M50

Updated 2026-11-30. Everything here is in the **RAW video** menu unless it says otherwise.

## The panel (fastest way to change things)

Press **M.Fn** in LiveView: six buttons appear along the bottom.

| Button | Choices |
|---|---|
| Preset | 2.5K 5x, 1080 5x, 1080 14b, 2.8K 5x, 1080 LL4K, 4K mode, OpenGate, 60p, FHD (rating in color above the name: green BEST, cyan GOOD, yellow MAX, orange SOFT) |
| FPS | 12, 15, 20, 23.98, 24, 25, 29.97, 48, 50, 59.94, Canon (photo mode); 72 / 80 / 96 only go above 59.94 with Short 1x (TEST) |
| ISO | Canon, auto, 100 ... 6400, Dual ISO 100/800, 100/1600, 200/1600 |
| Format | 12 LL, 14 LL, 10 / 12 / 14 raw |
| Timelapse | OFF, 0.5 s ... 60 s |
| More | Frame outline on/off, Silent photo on/off, 4K photo (TEST) steps, 4K photo size, card write size, ML menu |

**Two taps for anything:** tap a button and all of its choices appear as a grid above the panel
(the current one in yellow); tap the one you want. In **More**, the switches stay open so you
can flip several. Tap outside the grid (or the same button again) to close it without changing
anything. Arrow keys and SET never reach ML in LiveView, so it is touch only; **ML menu** opens
the full menu. "On-screen panel" in the menu: OFF, M.Fn opens it, or always shown. The panel also
stays up with silent photos on, so you can turn them off from More.

While a grid is open, the first REC press only closes it (press again to record: nothing may be
drawn or erased once a take runs). Half-shutter closes it too. Nothing is drawn during a take.

**Take length** (line above the panel): what the settings need from the card and what the card
gives at this size, e.g. `2560x1080 59 MB/s, card ~74: continuous` (green), or `about 25 s`
(yellow) / `about 8 s` (orange) before the buffer fills and the take stops. The card speeds are
from your 81 takes (it writes faster in bigger pieces); 10% is kept spare for card pauses.

## The rules that keep it from crashing

1. **Lossless only works in photo mode** (dial on M). In movie mode Canon keeps the encoder
   busy, so use uncompressed 10-bit there.
2. **During a take, only REC and half-shutter (AF) work** in photo mode. Touch, arrows, dials,
   the full shutter, MENU, INFO and Play are ignored until you stop. (In photo mode Canon
   doesn't know a take is running: a full press started a photo mid-take and the camera died.)
3. **ML draws nothing while recording.** The banner freezes until the take ends. (Any ML
   screen update during a take rebooted the camera.)

## Framing

- **The white/black outline is what gets recorded**, on any INFO screen, in photo mode at
  1x and 5x ("Recording frame" turns it off). In Open Gate it sits just inside the screen
  edge: the whole view is recorded.
- In **5x**, Canon only shows a 1203x802 patch of the sensor, but the 1080p crop records
  1920x1080 (1.6x wider) and the wide crop 2560x1090. A yellow line under the banner says how
  much more is recorded than shown. To see exactly what's recorded, press **INFO until the
  screen is clean**: ML then shows the true recorded area.

## The banner

Line 1: size, readout (1:1, 3x3, 3x5), format, fps, data rate, ML gain if set (`ISO~400`),
timelapse interval, and how long the card lasts (`card 48m`).

| Line 2 | Meaning |
|---|---|
| (nothing) | Good to go: it records continuously |
| INFO until clean = true framing | You're framing on Canon's view, not the recording |
| Too fast for card: stops ~N s | Lower resolution or bit depth, or use lossless |
| Lossless: photo mode only | Switch the dial to M, or pick a 10-bit preset |
| Encoder stuck: restart camera | Turn the camera off and on |
| Clipping N%: lower exposure | Highlights are blown in the recorded area |
| Dark: N stops to spare | Underexposed: raise ISO or shutter (more stops = more noise) |
| Exposure good: N stops to spare | 0.3-2.5 stops of room: fine |
| Timelapse: use M + manual ISO | Auto exposure would flicker |

## Presets (Quick setup), best first

**BEST** = every sensor pixel read (1:1), the sharpest the M50 can do, records continuously.
**GOOD** = 1:1 but 10-bit. **MAX** = biggest, at the card's limit. **SOFT** = the sensor
skips lines (1 row in 3 or 5): wider view, but soft with moire on fine detail.

| Rating | Preset | Camera | Image | Data |
|---|---|---|---|---|
| BEST | **2.5K wide (5x)** | Photo M, MF, magnify 5x | 2560x1090, 2.35:1 cinema, 12-bit lossless | ~53 MB/s at ISO 800: ran 82 s nonstop |
| BEST | **1080p (5x)** | Photo M, MF, magnify 5x | 1920x1080 16:9, 12-bit lossless | ~34 MB/s, most headroom |
| BEST | **1080p 14-bit (5x)** | Photo M, MF, magnify 5x | 1920x1080, 14-bit lossless: most grading room | ~42 MB/s |
| MAX | **2.8K wide (5x)** | Photo M, MF, magnify 5x | 2880x1168, 2.47:1, 12-bit lossless | ~72 MB/s: ran 16 s fine; may stop if the card stalls |
| GOOD | **1080p (4K movie)** | Movie, Canon size 4K | 1:1 crop, 10-bit | 62 MB/s |
| SOFT | **Open Gate** | Photo M | Whole 3:2 sensor, 1 row in 5 | stretch 1.67x in post |
| SOFT | **60p slow motion** | Photo M, no magnify | 1920x490 at 59.94 fps, 1 row in 5 | ~39 MB/s, stretch 1.67x |
| SOFT | **1080p full view** | Movie, Canon size FHD | Whole 16:9 view, 1 row in 3 | 62 MB/s, 10-bit |
| TEST | Open Gate 3x3 | Photo M | broken: two shifted copies of the picture per frame (M30-2036) | |

Rates are for lossless at low ISO; high ISO and busy detail (leaves, grass) need more.
The card measured 33-72 MB/s (median 58), with rare stalls of about 1 s. If "Too fast for card" shows, step down one preset.

For the best image: **BEST 2.5K wide**, ISO 100-400, shutter 1/50 at 24 fps, manual focus
(5x magnify is also your focus check).

Crop factor: a 1920-wide 1:1 crop is about 3.1x on top of APS-C, 2560 wide about 2.3x.
The 15-45 at 15 mm frames like roughly 75 mm in the 1080p crop.

## Frame rate

**Photo mode LV FPS**: 23.976, 24.000, 25, 29.97, 48, 50, 59.94, and experimental 20/15/12.
ML sets the sensor's frame timer directly.
- **1x** goes up to 59.94: real high-speed RAW. Play a 59.94 clip at 23.976 in the editor for
  2.5x slow motion.
- **5x** tops out at 29.97 (the 1:1 readout takes too long for more); faster choices are capped
  and the menu says so.
- Below 24: check the clip for a dark band at the bottom.
- **Shutter in photo mode**: very short shutters leave the bottom rows black at 1x, so ML keeps
  at least ~175 deg at 60p and ~90 deg at 24p (the menu says when it raised your angle).
- 120 fps isn't possible yet: Canon's High Frame Rate mode still runs LiveView at 60. The
  **High-fps readout (TEST)** in the Debug tab tries Canon's fast readout (see `TESTING.md`).

## Exposure and ISO

- Set ISO and shutter on Canon's normal screen (INFO until it shows them, then Q or touch),
  then INFO back to the clean screen.
- Turn on the banner's **Exposure assistant** and aim for "Exposure good". Earlier clips sat
  2-4 stops under, which means noise.
- **ISO from ML** (panel ISO, or menu Sensor gain (TEST)): sets the sensor's analog gain,
  ~ISO 100 to 6400, so Canon's ISO screen isn't needed. It patches Canon's gain table so its
  LiveView auto-brightness can't change the gain: no flashing (confirmed on the camera). Each
  level is one real stop (measured: ~ISO 800 -> 3200 = +2.1 stops). Not saved: "Canon" or a restart
  gives Canon its gain back. Photos taken while it's on use it too. The banner shows `ISO~N`.
- **ISO auto**: ML picks the level from the exposure assistant (keeps highlights 0.7-3 stops
  under clipping), one stop at a time, and holds it for the whole take: no pumping mid-clip.
- **Dual ISO**: half the sensor lines at a low ISO, half at a high one: ~3 more stops of
  dynamic range. The M50's sensor has two gain groups of 4 rows each, alternating (measured
  with the probe take, 2026-12-01), so the raw clip shows fine horizontal bands until merged:
  `card.sh import --dual` (HDR DNGs for Resolve). Don't use MLV App's own Dual ISO switch on
  these clips: it expects the older Canons' 2+2 line pattern. Highlights lose
  half the vertical resolution. Use lossless and a still-ish scene for the first tries.

## "Raw detect error"

Older builds often refused the first REC press with "Raw detect error" (an empty take in the
log). That was ML's black-level check tripping over the M50's sensor border, not your settings.
The 2026-12-01 build should fix it (not yet confirmed on the camera).

## Timelapse

**Timelapse**: 1 frame every 0.5-60 s, in any preset (the 5x crop too). The clip plays back
at 24 fps: 1 frame every 2 s for 10 minutes = 300 frames = 12.5 s. Use M with manual ISO and
white balance or it flickers. The converter keeps 24 fps for these clips; `card.sh list` marks them.

## Why some modes look softer

The sensor is 6000x4000. Video modes read only part of it:
- **1:1 (crop)**: every pixel of a small area. Sharpest, no moiré.
- **3x3 (FHD)**: 1 row and column in 3 over a 16:9 band. Good.
- **3x5 (Open Gate, 60p)**: 1 column in 3, 1 row in 5 over the whole sensor. Only ~800 real
  lines, hence the squeeze and the softness.

## Tests (T1..T7)

The Quick setup menu (RAW video) ends with one-pick tests T1..T7. Pick one, set Canon's mode
the menu asks for, press REC. On the PC, `contrib/m50/card.sh tests` prints PASS/FAIL per test.
The list and what each one checks is in `RESOLUTION-TESTS.md`.

Also in the RAW video menu: **4K movie FPS (TEST)** (movie mode, Canon size 4K) runs 15, 12, 10
or 20 fps for tall 1:1 crops, uncompressed. Normal presets put it back to 0.

## Before a shoot

```bash
contrib/m50/card.sh update          # latest build onto the card
contrib/m50/card.sh doctor          # build current? risky TEST settings left on? space?
```

## After shooting

```bash
contrib/m50/card.sh after           # all of the below in one go: report, list, import --dual, eject
contrib/m50/card.sh list            # what each clip of the latest session is
contrib/m50/card.sh report          # what happened: takes, how each ended, crashes, tests
contrib/m50/card.sh import --mlv    # previews + MLVs for MLV App, latest session only (--all: everything)
contrib/m50/card.sh import --dual   # DNGs, with Dual ISO clips merged to HDR (others untouched)
contrib/m50/card.sh report --stops  # also: how many stops each ISO level really gave
contrib/m50/card.sh stack           # night stack: newest clip's frames -> one clean raw photo
contrib/m50/card.sh stack M30-2037 --frames 24   # a given clip / number of frames
contrib/m50/card.sh eject
```

**Night stack** (`stack.py`): for a still scene, record 2-4 s instead of taking a photo. The
frames are aligned (small handheld shakes are fine), anything that moves through is removed,
and the rest is averaged into one 16-bit DNG in `thin/m50-dng/stacks`: 16 frames = 4x less
noise (2 stops cleaner), 48 = ~7x. Best on a tripod at ISO 800-3200 in the dark.

In MLV App: drag in from `/run/media/$USER/thin/m50-converted`, and stretch 3x5 clips (Open Gate, 60p) 1.67x
vertically. For Resolve, use `--dng` instead and import the clip folders.

## New presets (2026-12-01, from tests T1-T6)

| Quick setup | Camera | Picture | Tested |
|---|---|---|---|
| BEST 3K wide (5x) | photo M, 5x | 3072x1168 @ 23.98, 12-bit lossless | continuous (28 s) |
| BEST 4K band 15 fps (5x) | photo M, 5x | 4024x1168 @ 15 | continuous (19 s) |
| MAX 4K band 20 fps (5x) | photo M, 5x | 4024x1168 @ 20 | 14 s no drops; at the card limit |
| MAX 3.5K wide (5x) | photo M, 5x | 3520x1168 @ 23.98 | 33 s, buffer never filled |
| TEST 1440p 24 fps (4K movie) | movie, Canon 4K | 2560x1440 @ 23.98, 10-bit | needs ~105 MB/s: takes of a second or two |
| TEST 1620p 12 fps (4K movie) | movie, Canon 4K | 2880x1620 @ 12, 10-bit | about half the frames pink: not usable |

The 4K movie presets: 1) in movie mode with Canon size 4K, pick the preset; 2) set Canon's movie size
to **FHD, then back to 4K** (Canon then programs the slower frame into the sensor; REC refuses until
you do; Playback alone doesn't do it). Pick another preset to get 23.98 back. Don't press
Canon's own movie button with them. T7 = the 60p preset (shutter floor is automatic now); T8 is not working yet.

**Pink frames (4K movie at 12 / 15 fps)**: these are frames where the sensor slipped one row, not
lost frames. Importing with `card.sh import` (any mode) repairs them automatically since 2026-12-02.

## New (2026-12-02): lossless from Canon's 4K readout
- **BEST 1080p lossless (4K movie)** (Quick setup, and button 2 of the M50 Tests menu): movie mode,
  Canon size 4K. 1920x1080 1:1, 12-bit lossless, ~40 MB/s (was 59 MB/s uncompressed). Tested
  14.6 s until stopped (M02-1728). New: if a take stalls, restart the camera.
- **2240x1260 lossless from the 4K readout in photo mode** (M50 Tests, button 3 + "3 size"): press in
  movie 4K, again in photo M 1x (panel ISO Canon/auto), Playback + half-press, REC. Tested 42 s
  continuous (M02-1726); 2560x1440 runs a few seconds (card). A restart undoes the arm.
- First take after a restart can stop within a second (slow first frames); start again.
- Card write size (M50 Tests): lossless takes now write ~8 MB at a time (61 -> ~75 MB/s measured).

## Silent photos (new 2026-12-02, untested on the camera)
M50 Tests -> **Silent photo** ON, then half-press = a DNG of the LiveView raw frame, no shutter
movement (DCIM, next to the clips). The size is whatever the sensor sends at that moment: photo M 1x
= the whole view, 2008x804 squeezed (soft); 5x = 4200x1168 1:1; with the 4K arm (button 3) =
4368x2202 1:1 (~9.6 MP, sharp). RAW video is switched off while it's on; the video buttons turn
it off again. Module: ML/MODULES/silent.mo, enabled by ML/SETTINGS/silent.en (delete that file to
switch the module off). Uncompressed DNG only (the lossless copy lives in mlv_lite).
