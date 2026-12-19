# M50 trip guide (ABQ, 2026-12-19)

The card in the camera has the trip build: the touch panel's Preset grid only shows presets that
have recorded long takes without trouble. The 4K-readout modes are no longer in it, because they
stopped after half a second on 2026-12-18.

## Everyday video: use Canon's normal video

Use it for most things. You get sound, Canon's autofocus, takes as long as you like, and nothing
to set up. Use **1080p** (24 or 30): it uses the whole sensor width and keeps Dual Pixel AF.
Canon's 4K crops in 1.6x and its autofocus is worse.

## RAW video: for a few planned shots

Use it for shots worth the extra work: a sunset, a view from a tripod, something to grade later.
RAW records no sound (use your phone, see below), focus is manual, and every RAW preset is a crop.

1. Dial on **M**, lens on **MF**, press the magnify button once (**5x**).
2. **M.Fn** opens the panel. Tap **Preset**, then tap one:

| Preset | Picture | Card | Notes |
|---|---|---|---|
| **1080 5x** | 1920x1080, every pixel | ~34 MB/s, runs on | safest; start here |
| 2.5K 5x | 2560x1090 (wide 2.35:1) | ~45 MB/s, runs on | |
| 1080 14b | 1920x1080, 14-bit | ~42 MB/s, runs on | more shadow detail |
| 2.8K 5x | 2880x1168 | ~58 MB/s, runs on | |
| 3K 5x | 3072x1168 | ~60 MB/s, runs on (28 s tested) | widest sharp view |
| OpenGate | whole sensor, 1x (no magnify) | runs on | soft, but the full view |
| 60p | 1920x490, 1x | runs on | slow motion |

3. Set exposure on Canon's screen (shutter about 1/50 at 24 fps, ISO as low as the light allows).
4. **REC** to start and stop. The line above the panel shows how long a take can run
   ("continuous" in green is good).

Rules: don't touch the screen or change settings during a take, and don't press REC while a
panel grid is open (the first press only closes the grid). If the camera freezes or
shows an error, take the battery out and put it back; nothing is lost except that take.

Space: 1080 5x is about 2 GB per minute; the card has ~238 GB free.
Batteries: RAW in LiveView eats them, so take a spare.

## Sound for RAW clips (RAW records none)

1. **Set the camera clock** (Canon menu → Date/Time/Zone) to your phone's time, to the second.
   It is about 6 hours off right now (your photos say 17:41 for 11:41); ABQ is Mountain Time.
2. Before a RAW shot, start your phone's voice recorder and leave it running (one long
   recording for several clips is fine).
3. Press REC, then **clap once in front of the lens**. The clap makes the sound line up to the
   frame; without it the sync is within about half a second.

At home, m50kit.py (below) adds the sound for you.

## Photos: switch to RAW

Your photos today were JPEG only. **Canon menu → Image quality → RAW + L** costs nothing on
the camera and gives much more room afterwards (shadows, highlights, white balance, noise at ISO
1600+). That's the biggest single quality gain.

More resolution or quality (all Canon features, nothing experimental):
- **Panoramas** = more resolution. Shoot 3–8 overlapping frames (about 1/3 overlap) and stitch
  at home. A sweep of the Sandias makes a 60–100 MP picture.
- **Bracketing for sunsets and interiors**: Canon menu → Expo. comp./AEB, ±2 stops. Three shots
  per press, merged at home to keep both sky and shadows.
- **Night and low light**: on a tripod or wall, ISO 100–400 with a long exposure and the 2 s self-timer.
  Handheld: take 5–10 identical shots; stacking them at home cleans up the noise.
- **Timelapse** (sunset, clouds): Canon's Time-lapse movie, or the panel's Timelapse button for
  RAW frames.

Not ready yet (skip on this trip): silent photo, Dual ISO for photos, ML bracketing and focus
stacking.

## Back home (any PC)

The tools are on the camera card in **M50-TOOLS** (README.txt there says how to set up
Linux, Windows or Mac). Copy that folder to the PC, then one command does everything:

    python3 m50kit.py /path/to/card --audio phone-recording.m4a

It gives a normal video of every RAW clip, a copy with the phone's sound, and a .wav for Resolve.
