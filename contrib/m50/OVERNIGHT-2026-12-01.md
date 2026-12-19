# Overnight work, 2026-12-01 (from about 02:00)

Everything below is built and on the card (B2DA-30DA), but nothing new has run on the camera yet.
Nothing is committed.

**If you only have a few minutes, in this order** (restart the camera between experiments):
1. Normal shooting checks: REC starts on the first press; a 30 s **2.5K** and a 20 s **2.8K**
   take (faster card writes); the outline on the minimal INFO screen.
2. **Short 1x at 96 fps** (4x slow motion), below.
3. **Tall 5x** (1350, then 1440 rows = 2560 x 1440 at 1:1), below.
4. **Open Gate 3x3 run 4** with the send log, below.
Then plug the card in; `card.sh report` and `card.sh check` show most of it.

## Results from your tests last night

- **ML ISO doesn't flash** (you confirmed). The gain-table patch alone does it.
- **ISO levels are real stops.** ~ISO 800 → 3200 measured +2.11 stops (M01-0151 / 0150); the
  sweep (M30-1645..1651, a very dark scene) spans +6.05 stops for ISO 100 → 6400.
- **Dual ISO works on the M50.** The 12 s probe (M01-0211) shows the sensor has two
  interleaved row groups of 4 rows (repeating every 8) with separate gain: digit B drives one,
  digit C the other, A and D do nothing visible. ML's Dual ISO settings already put base and high
  on different groups, so they were right. My analyzer had printed a wrong verdict (it counted
  segments, and two look-alike patterns merged); it now reads the pattern by time and checks the
  setting itself ("MATCHES").
- **The panel's buttons:** not one arrow or SET press ever reached ML in LiveView. Canon handles
  them before ML sees them, so the panel is touch-only (that works).

## Fixed

- **"Raw detect error" / empty takes (should be fixed, please check).** ML checks the black
  border in 5 slices before a take. The M50's border is ~4x noisier on some row phases of every
  16 (which ones changes with the settings), and slice 4 kept landing on noisy rows while the
  reference sat on quiet ones: "Black 4/5: stdev too large", REC refused. Every empty take in
  your log had this. Slices now sample exactly the reference's row phase (src/raw.c). I couldn't
  reproduce the failure on the PC (the saved raw frame has a different pattern), so confirm it.
- **Dual ISO exposure meter**: it assumed 2+2 rows; it now samples both 4-row groups and judges
  clipping on the darker (low-gain) one.

## Open Gate 3x3: found why it never worked

- The send log (your run) shows which sensor lists photo mode really sends. The per-frame list
  index is SensorMode - 6: photo sends list 1, movie 3x3 is list 0. All earlier runs edited lists
  3 and 4, which photo never sends, and the setup list in the word order Canon doesn't DMA. So
  runs 1-3 changed nothing on the sensor; that's why they all gave identical 838-row frames.
- Photo vs movie 3x3 differ in only 11 registers of that list (2c, 41..46, 64, 65, 78, 93).
- **Run 4** (on the card): Quick setup **TEST Open Gate 3x3** now copies movie 3x3's list into
  photo's real list and sets rows, TG, front end and capture to match. New Debug item
  **"Open Gate 3x3 rows"**: 1164 (exact copy of Canon's movie 3x3, try first) or 1370 (full 3:2).
- The send log now counts repeats, so the per-frame sends no longer fill it.

### Test (about 5 minutes; restart the camera first)

1. Photo M, 1x, lights on, something detailed. Debug → **Open Gate 3x3 rows** = 1164.
2. Debug → **Sensor send log (TEST)**: select once ("Send log ON").
3. Turn the dial to **movie mode** (FHD), wait 3 s, Debug → Sensor send log again (writes
   what movie 3x3 sends). Back to **photo M, 1x**.
4. Quick setup → **TEST Open Gate 3x3**. Close the menu, Playback, half-press back.
5. What does the screen show? Record 3 s.
6. Debug → Sensor send log: select again (writes the log).
7. Restart. Photo M 1x, rows = **1370**, send log ON, then steps 4-6 again.
8. Card in the PC.

If it freezes: battery pull, a restart undoes it.

### Quick checks (any time, normal shooting)

- **REC on the first press**: start and stop a few takes in different presets. "Raw detect
  error" should be gone.
- **Faster card writes (please check)**: lossless takes now write up to 24 MB at a time instead
  of 6 frames. Your takes show the card runs faster with bigger writes (34 MB/s at 0.5 MB
  frames, 60 at 2 MB, 82 at 3.5 MB), and the spare speed is what refills the buffer after a
  card pause. Record a 30 s **2.5K** and a 20 s **2.8K** take; `card.sh report` shows each
  take's MB/s and card pauses (2.5K was ~60 MB/s before).
- **Outline on the minimal INFO screen**: the recording-frame outline should now show there
  too (it was hidden for ML's preview, which can't appear on the M50).
- **Dual ISO**: panel ISO → D100/1600, a contrasty scene (window + dark room), 5 s. On the PC,
  `contrib/m50/card.sh import --dual` merges it to HDR DNGs and makes a preview.

## New test: Tall 5x (a taller 1:1 band)

The 5x readout reads a 4288 x 1202 band at 1:1. At 24 fps a 5x frame lasts 1560 line periods,
so more rows fit, and I decoded every 5x value that depends on the height (rows register,
vertical window, timing chip, front end, capture). **Tall 5x (TEST)** sets them for 1350, 1440 or
720 rows (1440 = room for 2560 x 1440, 16:9, at 1:1: sharper than anything the camera
records now). It checks Canon's values first and changes nothing if they differ.

1. Restart. Photo M, manual focus, FPS **23.98** on the panel, **magnify to 5x** without
   moving the zoom box (it must stay centred), lights on.
2. Debug → **Tall 5x rows** = 1350. Debug → **Tall 5x (TEST)**: select ("ARMED").
3. Magnify **out to 1x and back to 5x**. A message says the new height.
4. What does the screen show? Debug → **5x framing snapshot** (saves the full band), then
   record 3 s with the **2.8K 5x** preset.
5. Restart and try **1440**.
6. Restart and try **720**, then set FPS to **48** on the panel and record with the **2.5K 5x**
   preset: that would be 2560 x 720 at 48 fps, every pixel read (2x slow motion at 1:1).

ML now caps the frame rate in 5x by the band's real height (rows + 45 line periods, Canon's own
margin), so 1440 rows tops out around 25 fps and 720 rows allows 48.

If it freezes: battery pull. A restart undoes it.

## New test: Short 1x (96 fps slow motion)

The 1x photo readout reads 838 rows and runs at most 59.94 fps. Fewer rows make the frame
shorter, using the same recipe as Tall 5x: **Short 1x (TEST)** reads 500 rows (up to ~97 fps)
or 600 (up to ~81). The **60p slow motion** preset records 1920 x 490 anyway, so at 96 fps
that's the same picture in **4x slow motion** (2.5x now). New FPS choices 72 / 80 / 96 (panel
and menu) only go above 59.94 when the rows are fewer.

1. Restart. Photo M, 1x, lights on. Panel preset **60p** (it sets 59.94).
2. Debug → **Short 1x rows** = 500. Debug → **Short 1x (TEST)**: select ("ARMED").
3. **Playback, then half-press back.** A message says the new height.
4. Panel FPS → **96**. What does the screen show? Record **5 s** (96 fps lossless is ~54 MB/s,
   close to the card's speed, so keep it short; 80 fps is ~45 MB/s).
5. Card in the PC: `card.sh check` and I'll look at the frames.

If it freezes: battery pull. A restart undoes it.

## Also changed

- Panel: a tap outside it closes it; the hint line only talks about tapping now.
- REC start retries raw detection for a few frames before giving up.
- Much less console writing to the card: during takes only blocked buttons are logged (was every
  event), and three messages that repeated thousands of times now print once.
- Dual ISO merge on the PC keeps full vertical detail in mid-tones (the old one interpolated
  every other 4-row group): error on fine detail 177 -> 48 in the self-test.
- New `card.sh check`: for the newest clips, says whether each frame is one whole picture
  (or the picture starts over partway down, like the broken Open Gate runs), dark edges, and
  jitter. Tested: it flags both broken Open Gate clips and passes 2.5K, 2.8K and movie 3x3.
- `card.sh report` summarizes the sensor send log, the Open Gate / Tall 5x / Short 1x logs, and
  each take's card pauses (slow writes), which is what ends takes early.
- Found what the per-frame "window" list is: Canon's electronic shutter (start/end lines), not
  the readout rows, so it can't undo run 4.
- The picture page is updated (version 11, with a highlights section): https://claude.ai/artifact/A8LyjPkzbKYiigJswC7R7h
- Full list of changes: `CHANGES-2026-12-01.md`.

## Binning test (2 minutes, tripod)

Does the M50 average (bin) pixels or skip them? Your 1x clip shows about 3-4x less pixel noise
than 1:1 at the same ISO: that fits **3 columns averaged, rows skipped**, which is what ML
assumes. Vertical binning (cleaner, less moire) would show up as a factor near 9 or 15. A clean
answer needs a still scene: on a **tripod**, aimed at a lamp-lit wall (dark to bright areas),
panel ISO **800**, record **3 s** each in **5x** (2.5K preset), **1x** (Open Gate preset) and
**movie FHD**. On the PC: `contrib/m50/ptc.py clip1.MLV clip2.MLV clip3.MLV` prints how many sensor
pixels each readout averages. If movie FHD bins rows, Open Gate run 4 (which copies movie's
settings) gets that cleaner readout too.

## Done after the break

- **Clips say what they are**: each new clip records its preset, readout, format and ISO;
  `card.sh list` shows the preset name.
- **No drawing during takes, enforced**: a core flag (`bmp_refresh_hold`, src/bmp.c) holds the
  compositor refresh for the whole take (mlv_lite sets it). Stray error messages from the writer
  (frame skips, card switching, card full) can no longer crash the M50 mid-take; they appear
  when the take ends.
- **Panel says how long a take can last** (line above the buttons): green "continuous", or
  about how many seconds before the buffer fills. Please compare with a real take.
- **Night stack**: record 2-4 s of a still scene, then `card.sh stack` makes one clean raw photo
  (16 frames = 2 stops less noise). Tested on your clips on the PC.

## Your morning test (results)

- **2.8K 5x: 29 s, 63 MB/s, no dropped frames** (M01-0747; you stopped it). The bigger card
  writes work.
- **REC indicator missing**: caused by the new "no screen updates during a take" guard. Now the
  screen updates at most once a second during a take, the pace the indicator always used.
- **Tall 5x (1440)**: the take recorded 2240 x 1406, but every frame ends at row 1168 (Canon's
  normal 5x height) followed by black rows and the next frame. The sensor ignored the change;
  only the capture got taller. `card.sh check` now says "FRAME ENDS EARLY" for this (it missed it).
- **Open Gate run 4**: same story, the picture repeats at row 840 (stretched look + purple strip).
- **Short 1x rebooted** at the LiveView restart: the front-end value did change (it does in
  Tall 5x too) to 501 lines while the sensor still sent 838. **Turned off** in the menu.
- Not done yet: night stack clip, binning (tripod), 2.5K.

- **60p dark bottom**: not framing; the shutter was too short (1/180). ML now keeps the shutter
  long enough (~175 deg at 60p). Quick setup Open Gate 3x3 is off until the rows really change.

Conclusion: editing Canon's lists in memory doesn't change the sensor's row count. Next step is
the send log during Tall 5x, which shows what the sensor really receives.
