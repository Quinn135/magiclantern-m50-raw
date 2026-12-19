M50 RAW tools: convert, render and add phone sound on any PC
=============================================================

What's here
  m50kit.py     imports everything from the card: Canon videos/photos and RAW clips (start here)
  mlvcrx        converter for the camera's lossless RAW clips (Linux, 64-bit, runs as is)
  mlvcrx-src/   its source, to build it on a Mac (see below)
  rawgrade.py   plain video from a RAW clip
  audiosync.py  adds the sound from a phone recording to RAW clips

Copy this folder to the PC first (the card is also the camera's card).


1. Setup (once)
---------------
Linux (Ubuntu/Debian):
    sudo apt install python3-numpy python3-scipy ffmpeg
    chmod +x mlvcrx

Windows: use WSL (it runs the Linux version as is).
    In PowerShell (as administrator):  wsl --install      then restart.
    Open "Ubuntu" from the Start menu, then:
    sudo apt update && sudo apt install python3-numpy python3-scipy ffmpeg
    Your Windows files are under /mnt/c/... (e.g. /mnt/c/Users/YOU/Desktop/M50-TOOLS),
    the card is /mnt/d/ or similar (check with: ls /mnt).

Mac:
    Install Homebrew (brew.sh), then:
    brew install python ffmpeg && pip3 install numpy scipy
    cd mlvcrx-src && make && cp mlvcrx .. && cd ..


2. Use
------
In a terminal, in this folder:

    python3 m50kit.py /path/to/card --audio /path/to/phone-recording.m4a

/path/to/card is the camera card, or a folder you copied the .MLV clips into.
Results go to ./m50-out:
    canon/2026-12-19/           Canon's own videos (MVI_*.MP4, with sound) and photos, by day
    videos/M19-1234.mp4         the clip as a normal video
    videos/M19-1234_sound.mp4   the same with the phone's sound
    videos/M19-1234.wav         the sound alone (for Resolve)
    converted/M19-1234.MLV      uncompressed clip (MLV App opens these)

Just copy Canon's videos and photos (fast, no RAW work):
                                 python3 m50kit.py /path/to/card --no-raw
More than one phone recording:  --audio rec1.m4a --audio rec2.m4a
CinemaDNG for DaVinci Resolve:   add --dng
Run it again any time: finished clips are skipped.

Sound off by a bit? Every clip:   python3 audiosync.py --nudge 0.2 ...   (+ = sound later)
Brighter or darker video:         python3 rawgrade.py converted/X.MLV out.mp4 --ev 0.5
