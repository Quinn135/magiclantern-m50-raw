# M50 test list (newest first)

## Next session (build of 2026-12-01 night)

The steps are in `OVERNIGHT-2026-12-01.md`: Open Gate 3x3 run 4 (rows 1164, then 1370) with
the sensor send log, a Dual ISO 100/1600 take, and checking that REC starts on the first press.

Each test is short. Afterwards, plug the card into the PC: the clips plus
`ML/LOGS/CONSOLE.LOG` hold everything needed to check the results.

If the camera ever hangs: pull the battery, put it back, and turn off whatever
TEST option you were trying.

Before you start:

- **Photo LV VD fix (exp.)** is currently ON in your saved settings. Its own help
  says to keep it OFF (it made the low-ISO dark band bigger), so turn it off.
- Use **manual ISO** (mode M) for RAW: auto ISO can shift exposure mid-take, and
  the clips then record ISO as 0 (the M50 has no known live auto-ISO value).
- Expose brighter: your clips sit at only 1-4 % of the sensor's range in the middle
  tones (the previews needed +2 to +4 EV). The new RAW histogram shows how far you
  can go before clipping.
- The **rawdump** module (ML Modules tab) is the developer's bring-up tool. Its menu
  holds experiments that hung the camera during development; turn it off unless you
  need it.

## Next session (build of 2026-11-30 night) — start here

New: **on-screen panel**, a **new no-flash gain method**, **Dual ISO**, **ML auto ISO**. (The
15:32 steps below are replaced by these.)

0. **First power-on.** This build changes how ML lays out its memory (to fit a second firmware
   patch page). By the numbers it fits with 47 KB to spare. If the camera **doesn't start**
   (black screen, green LED): pull the battery, take the card out, and on the PC run
   `contrib/m50/card.sh update --zip ~/.cache/m50-ml/magiclantern-1page-2026-11-30.zip`.
   That's all of tonight's features with the old layout. Everything below works with either.

1. **Panel:** photo M, RAW video on, LiveView. Press **M.Fn**: a row of 6 buttons appears at the
   bottom (Preset, FPS, ISO, Format, Timelapse, Frame). Left/right picks, up / SET / dial changes,
   INFO closes, M.Fn again opens the full ML menu. Try each button once. Does anything get stuck?
   Is the row in the way of Canon's icons? Then **tap the buttons**: tap one to pick it (yellow),
   tap it again to change it. If nothing happens, tap the 4 screen corners once each instead:
   the log shows where touches land. Also check Canon's own touch still works (touch AF, the Q
   screen). If touch acts strangely, set "On-screen panel" to OFF: that leaves Canon's touch alone.
2. **ISO, no flash:** panel ISO = 400 (or the menu: Sensor gain (TEST) = ~ISO 400). The menu
   line should say "no-flash table in". Does LiveView still flash or pump? Then **RAW video >
   ISO sweep (test)**: point at a still, dim, evenly lit scene (nothing that clips at ISO 6400),
   select it and don't touch the camera for ~30 s. It records 7 short takes, ISO 100 to 6400,
   by itself.
3. **ML auto ISO:** ISO = "auto". Point at a bright window, then at a dark corner: the banner's
   `ISO~auto N` should step up/down about once a second, without flashing. One 5 s take while
   panning from bright to dark (it should hold one level for the whole take).
4. **Dual ISO probe:** ISO = probe (menu: "Dual ISO probe"). Evenly lit wall, slightly defocused,
   nothing clipped, one 10 s lossless take. Back to Canon.
5. **Dual ISO:** ISO = "D100/1600". A scene with bright sky/window and dark shadows. One 5 s
   lossless take. On the PC: `contrib/m50/card.sh import --dual` merges it to HDR DNGs.
6. **High-fps readout (TEST)** from the 15:32 list (step 3 there). It now cycles through 4
   candidates: seq 6/10, seq 6/11 (Canon's HFR), seq 2/7 and seq 16/8 (other short readouts in
   Canon's frame table). For each: select, Playback and back, note what the screen does, 3 s
   take. Select until it says OFF. New: ML can now patch two
   firmware pages, so it works in the same boot as ML ISO, no restart needed (with the 1-page
   rollback build, restart between them as before).

PC side after the card is back: `contrib/m50/card.sh report --stops` (stops per ISO level),
`contrib/m50/dualiso_probe.py` on the probe take.

## Next session (build of 2026-11-29, 15:32)

Already learned: your gain takes M29-1519 (level 6), 1521 (3), 1522 (0) got bigger per frame
with gain (1.05 / 0.71 / 0.46 MB), so 0x2d really is sensor gain. ROM 0xe0b3a93c has Canon's
gain table: levels 0-6 only (= ISO 100-6400 analog). Menu now says "~ISO 100" .. "~ISO 6400".
On the PC: `contrib/m50/card.sh report` summarizes a session; `contrib/m50/rawstats.py` gives the
stops between clips.

1. **Gain, no flash:** photo M, 1x. RAW video > Sensor gain (TEST) = ~ISO 400. The menu line
   should say "no-flash hook in". Does LiveView still flash? Record 3 s at ~ISO 100, 400, 1600,
   6400 of the same still scene. Set it back to Canon (auto).
2. **Dual ISO probe:** same menu, last choice "Dual ISO probe". Point at an evenly lit wall,
   slightly defocused, nothing clipped. Record one 10 s lossless take. Set Canon (auto). (This
   maps which sensor lines each gain digit drives: the base for real Dual ISO, more dynamic range.)
3. Restart, then **High-fps readout (TEST)** (Debug tab, top): photo M, 1x, 60p preset; select
   (120), Playback, back; what does the screen show; 3 s take. Select (100), same. Select (OFF).

## Build of 2026-11-29, 15:20: no-flash sensor gain

Sensor gain (TEST) now filters Canon's own sensor writes (hook on its CMOS sender), so Canon's
auto gain never reaches the sensor: no flashing. The menu line says "no-flash hook in". Only one
such hook fits at a time: do the gain test and the High-fps test in separate boots (restart
in between). If the menu says "hook busy: re-send mode", restart and do the gain test first.

## Next session (build of 2026-11-29, 15:09)

From the 14:45 tests: CMOS reg 0x2d = sensor analog gain (7 levels); Canon's HFR mode still runs
LiveView at 59.95 (it only switches readout when its own H.264 starts). Outline fixed (it was
hidden in all photo modes).

1. **Recording frame:** photo M, Canon's normal screen. Open Gate: a thin frame just inside the
   screen edge (the whole view is recorded). 60p preset: a wide band. 5x crops: frame at the edge
   plus a yellow line "Records 1.6x wider ... than shown" (Canon's 5x view is smaller than the
   crop; INFO until clean shows the true recorded area).
2. **Sensor gain (TEST)** (RAW video menu): photo M, 1x, lens cap off, a still scene, banner
   visible. Step it Canon, 0, 1, 2 ... 6, about 3 s each, and read the banner's exposure line
   ("Dark: N stops" / "Exposure good" / "Clipping") at each step. Then one 3 s lossless take at
   level 0, one at 3 and one at 6 without touching anything else. Set it back to Canon.
3. **High-fps readout (TEST)** (Debug tab, top): photo M, 1x, Quick setup "60p slow motion".
   Select it once (says 120), then Playback and half-press back to LiveView. What does the
   screen show? Try a 3 s take. Select again (100), Playback, back: same. Select a third time
   (OFF), Playback, back. If it freezes: battery pull, it is gone after the restart.

## Next session (build of 2026-11-29, 14:45)

Results of the 14:35 build: no crashes (M29-1443 = 35 s lossless). 60p works (M29-1444/1445,
59.93 fps) but 1920x648 was just over the card, so the preset is now 1920x490 (2.35:1).

1. **Recording frame:** photo M, any INFO screen (Canon's normal one too). A white/black
   outline should show exactly what gets recorded. Check 1x Open Gate, 1x 60p preset, and 5x.
   Does it match what you get in the clip? (RAW video menu, "Recording frame" to turn off.)
2. **60p slow motion:** Quick setup "60p slow motion" again, 20 s: should not stop now.
3. **ISO register finder** (rawdump menu, read-only): photo M, LiveView, INFO for Canon's
   screen with ISO visible. Select it, close the menu, then within 60 s set ISO 100, 200,
   400, 800, 1600, 3200 (about 5 s on each). It says "done" at the end. This maps the sensor
   gain so the next build can set ISO from ML without touching Canon's settings.
4. **120 fps hunt:** movie mode, Canon High Frame Rate on, 120 fps setting, LiveView 5 s.

## Next session (build of 2026-11-29, 14:35)

Fixes: ML draws nothing during a take (that was the ImageController crash). In photo mode
only REC and half-shutter (AF) work during a take: touch, arrows, dials, full shutter,
MENU, INFO and Play are ignored until you stop. Timelapse now takes its first frame at once.

1. **Stability:** photo M, Quick setup "Open Gate (squeezed)", one 30 s take. Half-press
   for AF during it is fine; also try touching the screen (should do nothing).
2. **60p slow motion:** Quick setup "60p slow motion", no magnify, 10 s take. The banner
   line 1 should say 60p.
3. **25 / 50 fps:** Photo mode LV FPS = 25, a short take; then 50.
4. **120 fps hunt (no recording needed):** movie mode, Canon menu High Frame Rate = Enable,
   then Canon's own settings for 120. Open LiveView there for 5 s, then try a short
   uncompressed RAW take. Also visit 4K, FHD 59.94 and FHD 23.98 for a few seconds each.
   The log records the sensor readout and real fps of each ("Readout:" lines).
5. **Timelapse:** 1 frame / 1 s for 30 s, lossless.

## Next session (build of 2026-11-29, 04:34)

1. **Banner + exposure assistant**: photo M, any 5x crop preset, INFO until clean.
   Line 1 should end in `card NNm`; line 2 says Dark / Exposure good / Clipping. Point at
   a lamp: it should say Clipping. Is it believable compared with the RAW histogram?
2. **Recording HUD**: record 20 s. The banner turns red: REC time, frames, GB, MB/s,
   buffer %, card time left. Does it flicker or slow anything (dropped frames)?
3. **Zoom box lock**: in 5x, while recording, try moving the box. Expected: "Zoom box
   locked while recording", recording keeps going, no crash.
4. **Timelapse**: RAW video > Timelapse = 1 frame / 1 s, record ~1 minute. HUD shows
   "TL: N s of video, next in ..". Expected clip: ~60 frames, `card.sh list` says timelapse.
5. **1x crop (TEST)**, autofocus with the 1:1 crop. Photo M, AF on, rawdump module loaded:
   1. rawdump menu > **1x crop (TEST)**, select once ("hook in").
   2. Switch the lens/camera to MF, magnify 5x, wait 2 s, back to 1x. Switch AF back on.
   3. Select **1x crop (TEST)** again: swap ON. Leave LV and come back (Playback, half-press).
   4. Look: does LV still show a picture? Half-press: does AF work? Record a few seconds.
   5. Report what the screen did. Log: `ML/LOGS/X1CROP.TXT`.
   If it hangs: pull the battery. Nothing is kept after a restart.

## Next session: the presets (build of 2026-11-29)

RAW video menu, first item **Quick setup**. Pick a preset; the grey line under it tells
you which Canon mode to use and warns if the camera is not in it. Then press INFO until
the screen is clean (ML's preview then shows exactly what is recorded).

1. **1080p crop lossless (5x)**: photo mode M, magnify 5x, record ~20 s. Check: real
   1920x1080, continuous, and the log line "Photo LV: x5 VD table ..." (for 24p).
2. **1080p crop (4K mode)**: movie mode, Canon 4K 23.98, record 60 s. Check: does it stop?
3. **1080p full view (FHD)**: movie mode, Canon FHD 23.98, record 60 s. Same check.
4. Overlays with the clean INFO screen: histogram, zebras.

## Experiment: Open Gate 3x3 (full sensor, 1 row in 3 instead of 1 in 5)

Needs the rawdump module ON (ML Modules tab). May freeze the camera: pull the battery,
nothing is permanent (a reboot undoes it all).

1. Photo mode M, LiveView, RAW video ON, Quick setup "Open Gate (squeezed)".
2. Debug (rawdump) menu: **Open Gate 3x3 ARM (TEST)**, close the menu, wait for
   "OG 3x3 ARMED" (or "abort, nothing changed").
3. Leave LiveView and come back: press Playback, then half-press the shutter. If the
   picture looks the same, turn the mode dial off M and back.
4. rawdump menu: **Open Gate 3x3 GO (after LV restart)**: captures 1370 rows.
5. Record ~10 s. Success: the clip is about 2008x1340 (taller than 804), not squeezed.
6. Afterwards: **Open Gate 3x3 DISARM**, or just turn the camera off and on.

Whatever happens, bring the card: ML/LOGS/OG3.TXT logs every step.

## 1. Lossless in photo mode (Open Gate): should just work

1. Mode dial M, Photo mode LV (Open Gate) ON, Data format **12-bit lossless**.
2. Record about 10 seconds.
3. Play it back on the camera (Movie > RAW video > Playback, or File Manager).
   **Expected:** a real picture, a few frames per second, no longer squashed
   (Open Gate is now stretched 5:3 from the clip's metadata). This used to say
   "Lossless (CRX) clip, no preview".
4. Repeat with **14-bit lossless**.
   **Expected:** records and plays. New takes no longer use "rounded bits", so the
   PC converter decodes every frame (your old M28-1837 only had frame 0).

## 2. Lossless compact (TEST)

Data format **Lossless compact (TEST)**, Open Gate, record about 5 seconds.
This sets the DMA pack unit's depth field to 0. From `edmac-d8.c` (0/1/2 =
10/12/14-bit) it most likely gives **10-bit lossless**: the smallest files of all,
probably about a third of uncompressed 14-bit. Playback on the camera and
`mlvcrx` both detect the sample depth from the black level, so the clip is
readable whatever it turns out to be. `mlvcrx` prints "compact clip: samples
look N-bit". Check the recorded MB/s in the log ("Take: ... MB/s").

## 3. Lossless 1080p in movie mode (TEST)

1. Movie mode, Canon movie size FHD 23.98.
2. Data format **12-bit lossless**, then turn on **Lossless in movie mode**
   (just below Data format).
3. Record about 10 seconds.
   **Expected if it works:** 1920x1080 RAW at roughly 30-42 MB/s (your three 12-bit
   lossless takes came out at 0.62-0.83 bytes per pixel, 35-47 % of uncompressed;
   bright or noisy scenes compress less), under the card's ~60 MB/s, so 1080p takes
   stop stopping.
   Before, movie-mode lossless always recorded 0 frames.
4. Then record a short normal H.264 clip (RAW video OFF) to make sure Canon's own
   movie recording still works.
5. If 3 worked: Canon movie size 720p 59.94, 12-bit lossless. At the same 0.62-0.83
   bytes per pixel, 1280x720 at 60 fps is roughly 34-47 MB/s, so it should run
   continuously (your 720p60 10-bit take, M28-1343, needed 69 MB/s).

## 4. Crop mode via Canon's 4K movie mode

Canon's 4K mode reads the sensor 1:1 (4368x2202, earlier rawdump test), with
no line skipping and no squeeze.

1. Movie mode, Canon movie size **4K 23.98**.
2. RAW video ON, Data format 10-bit (or 12-bit lossless, with test 3's option on).
3. Resolution 1920, aspect 16:9 (or try 2560 x 1080).
4. Record about 10 seconds.
   **Expected:** a sharp 1:1 crop, no moiré, no 1.67x stretch needed. The field
   of view is narrow: 1920 of the sensor's 6000 pixels is a 3.1x crop on top of
   APS-C (2560 wide: 2.3x).

## Results so far (2026-11-28 evening)

- 4K-mode crop: **works**. 1920x1080 1:1 at a true 23.976 fps (M28-2338, 31 s at 12-bit,
  card wrote 71 MB/s). M28-2345 is a 34 s 10-bit 5x take.
- 5x crop: records 1:1 (2240x1168 and 1920x1080), but ran at **29.97 fps** while the
  file said 23.976: Canon uses VD row 13 in x5 and the patch only looked at rows up to 4.
  Fixed in the current build (needs a re-test); `mlvcrx` now corrects the frame rate of
  the existing takes from their timestamps.
- In movie mode the card writes 71-77 MB/s, faster than in photo mode (55-63).
- Overlays: **draw**, once Canon's LiveView display is in the clean INFO mode. The
  Overlay -> Global Draw line now shows "drawing OK" or what blocks it.
- x5 24p: **fixed** (VD row 13 rate 2 = 0x4df patched; M29-0009 measures 23.974 fps).
- Lossless, photo mode: **works**. 12-bit Open Gate 21 MB/s (M28-2349), 14-bit 37 MB/s
  with every frame decodable (M28-2350), x5 1:1 1920x1080 12-bit lossless 49 MB/s at
  29.97 (M28-2356, 20 s).
- Compact mode gives 12-bit samples, the same as 12-bit lossless.
- Lossless, movie mode: **not working**. Warm-up encode took 1.7 s or timed out, and
  every take recorded 0 frames: Canon's movie pipeline keeps the encoder busy.
- x5 24p: the row-13 patch did not apply. The next x5 take logs "Photo LV: x5 VD table
  ... not patched" with Canon's values.

## 5. Crop mode via photo-mode 5x zoom

1. Photo mode LV (Open Gate) ON, mode dial M, press the magnify button for 5x.
2. Record about 5 seconds, at ISO 100 or 200: a dark band at the bottom of the
   frame at low ISO is the sign that the 24p fix did not take.
   From the ROM, x5 (SensorMode 13) runs the same timer A as 1x photo LV, so the
   24p override engages. The VD table patch now follows whichever row Canon uses,
   and logs "Photo LV: VD table row M rate R = ..., patched for 24p" when it is
   not the 1x row. The "Photo LV: zoom x5, raw ... fps ..." line says what the
   sensor delivered (expected 23.976, about 4200 wide).

## 6. Exposure and focus overlays (new on the M50, OFF by default)

With **RAW video ON** (the raw-based tools use the raw buffer RAW video turns on;
without it they fall back to the normal LiveView picture), in the ML **Overlay**
menu, turn on one at a time, in LiveView:

1. **Histogram**, type RAW. It is computed from the raw sensor data, so it shows
   real clipping for RAW video (the most useful one for exposing to the right).
2. **Spotmeter** (RAW-based too).
3. **Zebras**. With the raw buffer available they switch to **RAW RGB** zebras,
   which mark where the sensor itself clips: the honest clipping warning for RAW.
4. **Focus peaking**: highlights sharp edges, handy for manual focus.
5. **Waveform**.

Each should draw over LiveView without leaving ghost copies. If one hangs the
camera, pull the battery: the setting is normally not saved, so it comes back OFF.
Tell me which one it was.

## 7. Sound via the H.264 proxy (optional)

RAW video has no audio. mlv_lite can run Canon's own movie recording, with sound,
next to the RAW take ("H.264 proxy", an advanced item in the RAW video menu; turn
on "Advanced" at the bottom of that menu to see it). Both go to the same SD card,
and Canon's 1080p H.264 needs about 7-8 MB/s, so keep the RAW stream under about
50 MB/s: 12-bit lossless if test 3 works, or 1920x800 10-bit uncompressed.

1. Movie mode, FHD 23.98, sound recording on in Canon's menu.
2. H.264 proxy ON, record about 10 seconds.
   **Expected:** an `.MLV` and an `.MP4` with the same start. The MP4's audio can be
   synced to the DNGs in Resolve (same length, starts together).

## PC side

After shooting, plug the card in and run, from the repo:

```bash
contrib/m50/card.sh import     # quick previews of every clip -> /run/media/$USER/thin/m50-previews
contrib/m50/card.sh eject
```

Or by hand:

```bash
cd contrib/m50/mlvcrx && make
./convert_all.sh /run/media/$USER/EOS_DIGITAL/DCIM/100CANON /run/media/$USER/thin/m50-converted
```

Then open `/run/media/$USER/thin/m50-converted` in MLV App. Or skip MLV App: add `--dng` to
write CinemaDNG folders that Resolve imports directly (colour matrix, levels, frame
rate and the Open Gate stretch included):

```bash
./convert_all.sh /run/media/$USER/EOS_DIGITAL/DCIM/100CANON /run/media/$USER/thin/m50-dng --dng
```

Your three old lossless clips (M28-1403, M28-1404 and M28-1836, all 12-bit
lossless) are already in `/run/media/$USER/thin/m50-converted`, as MLV and as DNG folders
(`*_dng`). Quick previews of every clip on the card are in `/run/media/$USER/thin/m50-previews`.
