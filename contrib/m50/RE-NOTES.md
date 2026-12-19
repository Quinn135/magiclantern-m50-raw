# M50 1.1.0 firmware notes (for ML development)

Addresses are for EOS M50 firmware 1.1.0 (ROM0 at 0xe0000000, code is Thumb: call address | 1).
Found by disassembling a local ROM dump (not included anywhere: it is Canon's code) and by
camera-side logging. "Verified" = seen working on the camera; everything else is from the code.

## Memory budget at boot

- cstart (0xe0040130) builds the DryOS init struct: user_mem_start 0xdc870 (= RESTARTSTART),
  user_mem_len 0x114920, sys_objs at +0x115120, sys_mem at +0x11e600 (len 0xe2200).
- ML takes [0xdc870, _bss_end) from user_mem. `src/boot-d678.c` spins forever if less than
  MINIMUM_USER_MEM_LEFT (0x80010) is left: black screen, green LED. Verified: that is exactly
  what 3 MMU pages did. `contrib/m50/memcheck.sh` computes the spare for a build.
- The MMU remap space (`generic_mmu_space`, 64 KB aligned) lives in `.bss.mmu_tail`, after the
  rest of `.bss`, so its alignment doesn't push other variables over a 64 KB boundary.
  Pages are never unmapped once used (`patch_mmu.c`), so the page budget is per boot.

## Sensor gain (ISO)

- CMOS register 0x2d = analog gain. Value = 4 digits (bits 4..19, one per channel group, 0..6)
  + a flag nibble. Levels 0..6 = ~ISO 100..6400; above that Canon's ISO is digital. Verified
  (ISOFIND logging; lossless frame size grows with the level).
- 0x33 follows the digits, one nibble each (digit <= 2 -> 3, else 1). 0x34..0x37 come as a set
  per step (1111 / 1111 / 1010 / f0f / f0f / f0f / e0e).
- FUN_e0824612 writes these into the accum list ([2] 0x2d, [3] 0x33, [4..7] 0x34..0x37), from:
  - ROM table 0xe0b3a93c: 5 sections x 7 steps of {0x2d, 0x33} words. Section 4 (0xe0b3aa1c)
    has Canon's own mixed-digit entries (44040 / 1131): per-group gain exists.
  - 7 RAM arrays of 7 pointers at 0x8b918 + k * 0x1c (each -> 4 words for 0x34..0x37).
    On camera (2026-11-30) entry 0 is 0x40d1fba8/0x40d1fbc8 (uncached RAM) and the words it points
    to are not small register values: this reading of the arrays is NOT confirmed, so mlv_lite
    leaves them alone (the ROM table patch alone runs).
  Canon's LiveView auto-brightness only picks the step. Callers: 0xe083463c (bl),
  0xe083ae4a / 0xe083bf9e (b.w).
- Accum list for the current mode: P + mode * 0x6c + 0x2f14, P = *(0xeedc + 0x18),
  mode = *(0xe0b3ab64 + SensorMode * 4 + 0xa8), SensorMode = *(0xef24 + 8).
- FUN_e0824d02 pushes a (reg << 22 | value) list, 0xffffffff-terminated, to the sensor by PIO.
  ML calls it; nothing in ROM0 calls it (no BL / B.W / literal / MOVW), so hooking it doesn't
  see Canon's writes. FUN_e0824e34 is the DMA sender for long lists.

## Frame timing and readouts

- fps = 27e6 / ((A + 1) * (B + 1)), timer A at 0xD0406198 (0x2d1 in photo LV), timer B at
  0xD04061A4. Canon rewrites B every frame in photo LV. Verified for 12..59.94 fps.
- VD table 0xe19f1ec4: 13 u16 per sequence row, column = rate, value = timer B. Short frames:
  seq 6 r10 0x1a5 / r11 0x1f9 (HFR, SensorMode 8), seq 2 r7 0x159, seq 16 r8 0x1cb,
  seq 19 r12 0x54.
- FUN_e00da4d0(x, seq, rate) -> SensorMode: seq 1 -> 7 (photo 3x5), 6 r0/1 -> 7, 6 r10/11 -> 8,
  11 -> 12 (4K), 13 -> 13 (5x 1:1, 4288x1202), 2 -> 9, 5 -> 6, 16 -> 10, 19 -> 11.
  SensorMode -> list mode: ROM 0xe0b3ab64 + 0xa8, [11,11,11,0,1,2,3,4,5,6,7,8,9,10].
- SetTgParam FUN_e00da8b4(a, b, &c): b+0xc seq, b+8 rate, b+0x14 zoom -> ctrl 0x123c8
  +0x60 / +0x64 / +0x68. Only caller FUN_e0084f20(obj, msg) (rawdump hooks it). It runs on mode
  changes, not per frame.
- In Canon's HFR movie mode, LiveView still runs seq 6 rate 0 at 59.95; only Canon's own H.264
  recording switches readout. Verified.
- Swapping SetTgParam's readout to seq 6 / rate 10 in photo LV (rawdump "High-fps readout")
  freezes the camera at once, then the screen goes black (2026-11-30, hook installed with err 0).
  The readout alone can't be changed: the rest of the LV pipeline must change with it.
- 5x view = raw x 2677..3880, y 213..1015 of the 4288x1202 band (box at default). Verified.

## Sensor setup lists (Open Gate work, 2026-12-01)

- ROM block 0xe19e0000.. is copied to RAM at boot (RAM = Q - 0x4b9c, Q = *(0xeedc + 0x1c),
  e.g. 0x405fc000) and Canon reads only that copy. ROM patches there do nothing; RAM writes do.
- Full sensor setup lists (442 CMOS words, reg order 0..0x1fa, sent by DMA at LV start; header
  `ffff ffff XX00 0301 ffff x6`): 0xe19e0c54 full-res (64=11101), 0xe19e1acc **3x3 full window**
  (64=222202, 93=2a5, 41..46 = 2b2..2e4), 0xe19e28c4 photo LV 1-in-5 (64=211012, 93=77).
- Per-mode lists: vsync (91 words) at 0xe19e2fc0 + mode * 0x180, accum (22 words) at
  0xe19e3bc0 + mode * 0x6c (= P + 0x2314 / P + 0x2f14 in RAM). Mode = SensorMode list mode.
- TG lists (addr, value, 0 triplets), one per SensorMode, 0xe19e5130 + SM * 0x21c. D04061B8 there
  = rows / 2 + 1 for skip modes (SM7 0x1a4 -> 838, SM6 0x247 -> 1164) and = rows for 1:1
  (SM12 0x89a = 2202, SM13 0x4b4 ~ 1202). Canon writes D04061B8 = 0 after setup ("SetGreset",
  code at 0xe083af22 via FUN_e083bf58), so it reads back 0.
- M30-2036 (OG 3x3 run): rows really were read 1 in 3 (objects 1.6x taller than 3x5), but each
  frame had ~838 rows + ~28 blank, so the 1370-row capture held two frames (copy 2 = 866 rows +
  212 px later, correlation 0.997).
- Runs 2/3 (M01-0129/0136/0137): adding Canon's 3x3 setup values to the RAM setup list (all of
  them: back to 1-in-5; only 0x41..0x46 + 0xe2..0xe5: no change) never moved the cap; frames
  repeat after 838 rows at 23.98 AND 59.94 fps: a row count, not the frame time.
- Asking SetTgParam for seq 5 / rate 4 (movie FHD 3x3) in photo LV: the TG reports 5/4 but
  SensorMode stays 7 (raw 2096x838), SetTgParam is then called again and again (LV restart loop)
  and the screen freezes / goes black. Seq alone is not enough: SensorMode and everything that
  follows it are decided upstream of SetTgParam. Next: find who fills the b struct (seq +0xc,
  rate +8) and make Canon pick seq 5 there, so every list follows.

## What Canon sends to the sensor (send log, 2026-12-01)

- Senders: PIO 0xe0824d02 (via stub 0xe082cb68, 73 call sites in 0xe0834xxx..0xe0835xxx),
  DMA 0xe0824e34 (via 0xe08250a0). The PIO one DOES have callers (an earlier scan missed them).
  rawdump "Sensor send log (TEST)" hooks both (one MMU page) and logs every list.
- List offsets from P (= *(0xeedc + 0x18), RAM copy of ROM 0xe19e0cac): vsync 0x2314 +
  index * 0x180 with **index = SensorMode - 6** (photo SM7 -> 1, movie FHD SM6 -> 0, 4K SM12 -> 6,
  5x SM13 -> 7); accum 0x2f14 + index * 0x6c with index = SensorMode - 3 (photo -> 4); small
  mode lists 0x33b8 + 32 * SM, 0x3594.., 0x3754 / 0x376c / 0x3784; per-frame window list 0x3d14
  (41..46, 50, 9d; Canon recomputes it).
- Photo LV start: DMA 0x13d0 (3x3 setup, u16-swapped order) then 0x21c8 (photo setup), small
  lists, vsync list 1, 0x3594 list, accum 4; then every frame accum 4 + the 0x3d14 list.
- vsync list 1 (photo, 838 rows) vs list 0 (movie 3x3, 1164 rows) differ only in 2c, 41..46,
  64, 65, 78, 93. accum 93 = (rows - 20) / 2 for skipping modes, rows + 1 for 1:1 (5x, 4K).
- The per-frame list P+0x3d14 is the electronic shutter, not the rows: built by 0xe083466a each
  frame (sent by 0xe0834cbc after the accum list): 41/43/45 = s+3/+2/+1, 42/44/46 = e-3/-2/-1,
  50 = frame length, 9d = frame length - 2 (-3 in SM13); s = exposure start + a small per-mode
  offset (ROM 0xe0b3aadc: 0x18, 0x1b, 0, ...), e from the exposure code (FUN_e044fec2).
- accum 0x68 = vertical readout window, start / 2 << 11 | end / 2 (units of 2 sensor rows):
  photo 0xe7f5 = 28..2037 (4018 rows), movie 3x3 0x5c756 = 184..1878 (3388), 4K 0xf6627 =
  492..1575 (2166), 5x 0x17452f = 744..1327 (1166); each about the rows read times the skip.
- Front end rows (reg D041224C), one entry per SensorMode in the RAM block (ROM 0xe19e8e4c +
  SM * 0x2f0; Q + 0x5740 for SM7): rows + 1, except 5x (SM13) = 2 * rows + 3 (0x967).
- TG list entries for SM13: a4 / b8 at Q + 0x2104 / 0x2140 = rows + 2 (0x4b4).
- Photo 1x (SM7) height values: vsync list 1 and accum 4 reg 0x93 = (rows - 20) / 2 (0x199),
  accum 0x68 window 0xe7f5 ~ (rows - 34) * 5 sensor rows, TG a4 / b8 at Q + 0x145c / 0x1498 =
  rows / 2 + 1 (0x1a4), front end Q + 0x5740 = rows + 1 (0x347). Native 60p frame = 0x26f line
  periods for 838 rows. rawdump "Short 1x" and "Tall 5x" use these (untested as of 2026-12-01).

## Dual ISO (verified by probe, 2026-12-01)

- Gain digits of reg 0x2d: B and C each drive one of two interleaved row groups, 4 rows each
  (period 8). A and D: nothing visible. All four = whole frame (+4.05 stops at level 4).

## Black level check

- The left optical-black bar is ~4x noisier on some row phases mod 16 (1, 9, 10, 12, 13 in
  SNAP1.DNG). ML's per-slice check aligned slices only mod 4, so slice 4 failed ("Raw detect
  error", empty takes). `src/raw.c` now aligns them mod 16.

## GUI and touch

- GUI events (raw param): 0x20 REC (after 0x61), 0x5b/0x5c half-shutter (+0x5f/0x60), 0x79
  periodic, 0x5d/0x5e and 0x7b..0x7d probably full shutter, 0x7f / 0x81 / 0x80 touch down /
  move / up, 0x2d..0x34 arrows, 0x1a M.Fn, 0x04/0x05 SET, 0x02/0x03 dial, 0x08 INFO, 0x06 MENU.
- In photo LV, M.Fn press = 0x1a, release = 0x1b (2026-11-30, panel key log).
- No GUI_Control: `platform/M50.110/function_overrides.c` posts fake events with
  gui_enqueue_message (0xe004efcc).
- Touch: RegisterReceiveTouchEventCallback = 0xe0144810 (eventproc DebugTch_RegNotifyTouch uses
  it with a printer "test (X:%d,Y:%d) Touch:%d, ID:%d" at 0xe0129e3c). For the M50 panel (type
  2, FUN_e012d16c) there is ONE slot: *(0x8f8c) + 0x18, or 0x8f8c + 4 before the driver object
  exists. mlv_lite wraps it. Verified 2026-11-30: r0, r1 = screen x, y (0..719, 0..479), r2 = 1 down
  / 0 up, r3 = touch id; panel taps work.
- In photo LV, arrows / SET never reach ML's GUI task (panel key log, 2026-12-01): Canon takes
  them first. M.Fn does arrive (0x1a press, 0x1b release).

## Drawing

- Any ML bitmap change triggers Canon's Ximr compositor (XimrExe via refresh_yuv_from_rgb in
  `src/bmp.c`). During a take that collides with the encoder: ASSERT ImageController.c:905.
  Verified. Draw nothing (bmp_*, NotifyBox, menus) while recording.
- ML overlays only show on Canon's clean INFO screen: *(0x13CC8) == 3.

## Lossless (CRX)

- Canon's CRX encoder via ALGSMGR; MLV videoClass flag 0x1000, +0x2000 12-bit samples, +0x4000
  compact TEST. Rounded-bits fields 1..3 give undecodable streams: always field 0.
- Decoders: `contrib/m50/mlvcrx` (PC, LibRaw-based) and `modules/raw_video/mlv_play/crx_m50.c`
  (camera, bit-exact port).
