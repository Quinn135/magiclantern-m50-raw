# How big can it record? (2026-12-01)

Picture: `resolutions_2026-12-01.png`. Numbers: `rescalc.py` (any size: `rescalc.py 3072 1168 23.976`).

## What the sensor really sends (from the camera log)

| Readout | Camera mode | Real pixels | Kind |
|---|---|---|---|
| 5x band | photo M, magnify 5x | 4200 x 1168 | 1:1, sharpest |
| 4K movie | movie, Canon size 4K | 4368 x 2202 | 1:1, but movie mode records uncompressed only |
| FHD movie | movie, Canon size FHD | 2008 x 1128 | 1 row and column in 3 |
| Open Gate | photo M, 1x | 2008 x 804 | 1 column in 3, 1 row in 5 (stretch 1.67x) |

Every taller readout tried so far (Open Gate 3x3 1164 / 1370 rows, Tall 5x 1350 / 1440) still gets
the same rows from the sensor; the rest of the frame is a repeat or black. Those clips (M01-0129,
0137, 0752, 0754) are not usable.

## What should run (predicted, 12-bit lossless, typical scene)

- 23.98 fps: **3072 x 1168** continuous at 1:1 (2880 x 1168 tested, 29 s, no drops); 3520 x 1168 for ~10 s
- 20 fps: 4200 x 1168 continuous (busy scene: 3072)
- 12 / 15 fps: **4200 x 1168**, the whole 5x band
- 29.97 fps: 2560 x 1168 continuous, 3072 x 1168 for ~10 s
- 4K movie, 10-bit: 2240 x 936 continuous, 2560 x 1070 for ~10 s

Model: ~100 MB buffer for lossless (51 MB shoot memory + the encoder's two rings), 51 MB in movie mode;
writes of up to 32 frames / 30 MB. Checked against 7 real takes (`rescalc.py --check`); it errs on the safe side.
Card speed above 21 MB writes is unmeasured (assumed 82 MB/s) until the camera's "Writes:" line reports it.

## Camera tests: pick one, press REC (about 10 minutes)

Each test is one entry at the end of **RAW video → Quick setup** (T1..T8). Picking it sets the
size, format and frame rate; the clip remembers which test it was. Canon's mode (5x / movie 4K)
is still yours to set; the menu line says what's needed.

| Test | Camera mode | Record | What it answers |
|---|---|---|---|
| **T1** 3K 24 | photo M, MF, magnify 5x | 20 s | 3072x1168 1:1 continuous at 23.98? |
| **T2** 4024 band 15 fps | photo M, 5x | 15 s | the whole 5x band (4024x1168) continuous at 15? |
| **T3** 4024 band 20 fps | photo M, 5x | 10 s | can the lossless encoder do 95 Mpixel/s? |
| **T4** 3.5K 24 buffer | photo M, 5x | until it stops | how long the ~100 MB buffer lasts (predicted ~10 s) |
| **T5** 4K movie 15 fps | movie, Canon size 4K | 10 s | 2560x1440 1:1 (16:9, taller than 5x can) at 15 fps |
| **T6** 4K movie 12 fps | movie, Canon size 4K | 10 s | 2880x1620 1:1 at 12 fps |
| **T7** 60p shutter floor | photo M, 1x | 5 s | 60p without the black bottom band |
| **T8** 4K photo 2560x1440 | photo M, 1x, after the 4K arm below | 10 s | 1:1 16:9 from the 4K readout, lossless |

**4K readout in photo mode (the big one, do it last).** Debug → **4K readout in photo (TEST)**
(rawdump), select once ("ARMED"), then Playback and half-press back. A message says the
SensorMode and capture size: **12 / 4368x2202** means Canon's 4K readout now runs in photo mode,
where lossless works. Pick **T8** and record 10 s. If the screen goes black, freezes or reboots:
battery pull; a restart undoes everything (it's all in RAM). Canon's own 4K record is used, so
no firmware asserts should fire, but the display path in photo mode is untested.

- T5/T6: ML slows the 4K readout itself (new "4K movie FPS (TEST)" item). Don't press Canon's
  own movie button. If the screen goes black or freezes: battery pull; a restart undoes it.
- After the tests, pick a normal preset again (it puts the 4K frame rate back to Canon's).
- Then card in the PC: `contrib/m50/card.sh tests` prints PASS / FAIL per test with the measured
  numbers and a short block to paste back to me. `card.sh report` also shows card speed by write
  size (the new "Writes:" line), which is the card's real ceiling.

Still waiting from before (rawdump, Debug tab): the 1-minute **send log during Tall 5x** — the
only way to learn why the 5x band won't get taller.

## Why not lossless in 4K movie mode?

Not yet. Canon's memory manager takes the lossless encoder's output buffers back in movie mode,
so encodes wait forever (and a timeout broke the next photo takes on 2026-11-28); the menu switch
"Lossless in movie mode" is forced off for that reason. A fix means giving the encoder buffers of
our own (Canon's AddEncBuffer) — riskier, next session. Even then a full 4368x2202 frame would need
~150 MB/s; a ~2300x1300 window is the realistic gain.

## Results, 2026-12-01 ~16:00 (`card.sh tests`)

| Test | Clip | Result |
|---|---|---|
| T1 3072x1168 @ 23.98 | M01-1606 | continuous (28 s, stopped by you), card 62 MB/s |
| T2 4088x1168 @ 15 | M01-1607 | continuous (19 s); left 64 columns black -> band is really 4024 wide (fixed) |
| T3 4088x1168 @ 20 | M01-1608 | 14 s, no drops, encoder kept up (~95 Mpixel/s) |
| T4 3520x1168 @ 23.98 | M01-1609 | 33 s and the buffer never filled (needs 67, card 64) |
| T5 4K movie 2560x1440 @ 15 | M01-1610 | **works**: whole 1:1 16:9 picture, steady; preview blinks purple (display only) |
| T6 4K movie 2880x1620 @ 12 | M01-1611 | runs 12 fps (checker false FAIL fixed); picture to check |
| T7 60p | M01-1612 | no black band: the shutter floor works |
| T8 4K in photo | - | readout switched (SensorMode 12, 4368x2202 raw) but Canon asserted "PSaveTiming" (ImageSequenceStore.c:217) within seconds -> error popup, crash logs. Being analysed |

Card: every write stayed under 8 MB yet ran 61-67 MB/s; writes go out as soon as frames are ready,
so the bigger write cap never came into play. The card's real speed here is ~62-71 MB/s.

## Next: T8 again, attempt 3 (about 3 minutes)

Attempt 2 (2026-12-01 evening): "0 timing fixes". Photo and movie use the *same* timing tables, and
the 4K entries are filled, yet Canon still got PSaveTiming = 0 in photo mode, so something else in
the photo path skips it. Attempt 3 changes Canon's check itself: when it gets 0, it uses movie 4K's
value instead of stopping (an MMU code patch, undone by a restart). It needs a free patch slot, so
**ML ISO must be off** (panel ISO on Canon / auto).

1. Restart. Pick any normal Quick setup preset; panel ISO = Canon/auto.
2. Movie mode, Canon size **4K**. Debug -> **4K readout in photo (TEST)**: select once
   ("4K timing saved (PSave x/y)"). Note x/y.
3. Photo M, 1x. Select it again ("ARMED"). If it says "no room for the PSave fix": ISO isn't off.
4. Playback, half-press back. What does the screen do? If it runs: **T8**, record 10 s.
5. Card in. OG3.TXT now logs Canon's timing values in both modes and after the LiveView restart.

If it errors again: battery pull, restart; nothing persists.

### Attempt 3 result (2026-12-01 night)
PSaveTiming fix worked (no assert there). At LV back +0.5 s P was right (rod 8ad, rps 965, +0x28 4);
at +2.5 s P rod/rps/+0x28 = 0 and timer B = 0x1f0, then Canon asserted Vram.c:287 `dwHdCount`.
Likely photo LV switches frame-rate index on its own (brightness) while keeping seq 11, and row 11
only has rates 3/4. Next try (RAM only): in k4_task photo arm, fill every zero entry of row 11 in the
10 tables from the rate-4 column (skip where rate 4 is 0); log TG seq/rate (0x123c8+0x60/+0x64) and P
every 100 ms for 8 s to confirm which rate it switches to.
