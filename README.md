# Miruro3DS

ani-cli for the **New 3DS**: search anime, pick an episode and stream it, with subtitles, entirely on the console (no PC or server needed). Video is decoded by the New 3DS hardware decoder (MVD) and scaled to the screen by the GPU, audio is decoded by ffmpeg on the CPU and played through the DSP.

Uses the same source as ani-cli 5.2 (miruro). Based on [ani3ds](https://github.com/affemitwaffe091/ani3ds) 0.3.0.

**New in 0.4 (Miruro3DS):** subtitles in a proper TrueType font, touch controls for the player on the bottom screen, and downloads to watch episodes offline.

Since 0.3 it has a graphical interface that works like visiting a website: the site's home page sections, search, and a page per anime with its episodes, with covers and backdrops on both screens. The classic text interface is still there (Settings → Interface).

## Downloads (watch offline)
- On an anime's page press **X** (or tap the download button next to Play): download the selected episode, or **Y** every episode from it to the end of the series
- Downloads run in the background while you browse; they pause while a video plays and continue afterwards, also after restarting the app (finished parts are kept). Without Wi-Fi the queue waits
- The quality is set in **Settings → Download quality** (360p, 480p or 720p; the tallest stream up to it is saved), separate from the streaming quality
- **Settings → Segments at once** (1-9, default 4): how many parts of an episode download at the same time; more is usually faster on a good connection
- **Settings → Download power:** *Normal* spreads downloads over the New 3DS's extra core and the app core (leaving the system core free for Wi-Fi and SD card I/O); *Eco* keeps them on one core to save battery. Both settings apply from the next episode in the queue. The Downloads tab shows the speed
- The **Downloads** tab lists them with progress and size: A plays (no Wi-Fi needed), Y deletes or cancels; failed ones are retried with A. Downloaded episodes also play from the card when chosen on the anime's page (green dot in the episode grid)
- Subtitles are saved with the episode; HLS streams are saved segment by segment (also with a separate audio track or encrypted segments) with playlists pointing at the local files
- Space depends on the stream's bit rate: expect a few hundred MB per 24-minute episode at 480p and more at 720p

## Continue watching and updates
- An episode you stop before its end opens at the same spot next time, also after closing the app (`positions.txt`); watched to the end (or into the credits), it starts from the beginning again. The play button shows "Resume … at m:ss"
- **Settings → Updates:** the newest release on GitHub is looked for at start (Auto / Off); "Install" downloads its CIA and installs it like FBI does; restart the app afterwards

## Player controls
The bottom screen shows touch controls while a video plays: title and episode, battery, a seek bar (tap or drag; the target time shows while dragging), stop, back / forward 10 s, play / pause, next episode, and quick settings for subtitles, subtitle size, volume and the top screen width. The buttons work as before. With the bottom screen turned off (SELECT), a tap turns it back on.

## Graphical interface
- **Home** like the site's: Continue watching (your history), Spotlight, New episodes (sub and dub), Airing now, Upcoming, as rows of covers
- **Top screen** shows the focused show: backdrop, cover, title, type, season, episodes, studio, score, status, sub/dub counts, genres and synopsis (the site's lists only carry all of that for Spotlight; for the others the show's page is fetched in the background once you stay on an entry for a moment, which also makes opening it instant)
- 800 px mode (Settings: Top screen) applies to the interface too: twice the detail across, the same layout
- **Search** with the system keyboard, results as a cover grid; like on the site, more results load as you scroll down (24 per page)
- **Anime page**: header with details, synopsis or the selected episode (still picture, title, length, air date, filler, description), episode grid (last watched marked, fillers in orange, ranges of 100 for long shows), sub/dub switch, play button
- After an episode you are back on its page with the next one selected
- **History** tab (remove entries) and **Settings** tab (everything from the classic touch settings, plus cover pictures on/off and the interface)
- Touch: tap to select, tap again to open, drag to scroll; or buttons only
- Lightweight: pages load in the background while the screens stay usable; pictures are fetched in the size they are shown (AniList's small covers, about 10 KB each) and decoded on the New 3DS's extra core; before a video plays all of it is freed, so the player has the same video memory as before
- Covers for history entries from older versions are looked up once in the background

## Features
- Search, episode lists, watch history ("continue")
- Sub / dub, subtitles (VTT/SRT/ASS) drawn on the video in Noto Sans SemiBold with a soft outline (UTF-8: accents, dashes, quotes as they are), sharp in 800 px mode, size adjustable from 75 to 200 %
- HLS streaming up to 720p (pick 480p or 720p as the maximum, cinema-wide 720p like 1690x720 included), also with a separate audio track
- Clean picture: the GPU scales the video to the screen with smoothing (no line patterns in dark scenes)
- 720p is shrunk to half size by the hardware decoder and then scaled by the GPU, so even busy 3D CG shows play at full frame rate
- Picture and sound stay in sync: if the decoder can't keep up, it leaves out single frames that nothing else depends on instead of falling behind
- Survives short Wi-Fi drops: downloads wait for the connection and resume where they broke off
- Seeking lands on the keyframe at or just before the target (up to a few seconds early), so the picture starts at once
- Checks the servers of an episode and plays one that has a stream up to the chosen maximum; if it fails, the next one (continuing at the same spot)
- Checks up to two mirrors in parallel within the preferred subtitle group and stops the other check when one reaches the requested quality
- Blocks known ad, tracking, phishing, and malware domains in the background, including redirects. This covers Miruro3DS traffic. Content served from an allowed host can still contain ads or unsafe files.
- Closing the lid pauses playback (buttons are ignored while it is closed); press A to continue after opening. If the console sleeps, playback reopens at the same spot after waking up
- Uses the free RAM as buffer (about 65 MB: minutes of read-ahead, and jumps back or forward inside it play without downloading again)
- Settings: sub/dub, subtitles, max quality, download quality, top screen 400 or 800 px wide (default 800), subtitle size
- 800 px mode: the New 3DS wide mode, twice the pixels across
- Episode menu after playback: next, replay, previous, choose episode
- Bottom screen while playing: touch controls with buffer, bit rate and frames per second

## Controls
**Graphical interface:** D-pad / Circle Pad move, A open, B back, L / R switch tabs, X search, Y refresh (Home) / remove (History), START exit; touch works everywhere

**Anime page:** A play the selected episode, X download, Y synopsis / episode, L / R previous / next 100 episodes, tap SUB / DUB to switch

**Downloads tab:** A play / retry, Y delete

**Classic interface (home):** A continue, X search (scroll past the last result for more), Y remove from history; settings: tap them on the bottom screen

**Playback:** A pause, B stop, Left/Right 10 s, L/R 1 min (presses add up and jump together 1 s after the last one), START go to a minute (number keyboard), Y subtitles, D-pad up/down subtitle size, X next episode, ZL/ZR volume (25 % steps up to 400 % for quiet videos, remembered), SELECT bottom screen off / on (back on when you return to the menus); touch controls on the bottom screen (changing the screen width reopens at the same spot)

**Everywhere else:** SELECT switches between the graphical and the classic interface

## Requirements
- New 3DS / New 2DS XL (the MVD hardware decoder does not exist on the old models)
- Install as **CIA** (a .3dsx cannot use the `mvd:STD` service)
- Wi-Fi with roughly 2-3 Mbit/s for 720p
- 480p and 720p play smoothly, also heavy 3D CG shows, in 400 and 800 px mode

## Install with FBI
In FBI, open **Remote Install → Scan QR Code** and scan this code. It always installs the CIA from the latest release.

<img src="3ds/fbi-qr.png" alt="QR code: latest Miruro3DS.cia" width="200">

Or download `Miruro3DS.cia` from [Releases](https://github.com/anon-uk/Miruro3DS/releases/latest) and install it with FBI. It has its own title ID, so it installs next to ani3ds. On the first start the history and settings of ani3ds (`sdmc:/3ds/ani3ds/`) are copied over.

## Limits
- 1080p-only streams cannot play (the MVD system module crashes on 1080p); servers that only have 1080p are skipped
- The app refuses streams larger than 1920x720

## Files on the SD card (`sdmc:/3ds/Miruro3DS/`)
- `history.txt` (keyed on AniList ids like ani-cli; entries from 0.1.x are converted when you open them), `covers.txt` (the history's cover pictures, kept apart so `history.txt` keeps its format), `config.txt` (mode, subtitles, `maxq=`, `wide=`, `subsize=`, `ui=gui|text`, `pics=`, `vol=`, `dlq=`, `dlpar=`, `power=eco|normal`), `downloads/` (one folder per episode: `info.txt`, playlists and segments or `video.mp4`, `subs.vtt`), `log.txt` (links in it are shortened to host and file name, so a shared log contains no working stream link)
- `debug` (empty file): verbose player log (decode times, A/V sync, network) with full links, for testing
- `nol2` (empty file): run with the New 3DS L2 cache off

## Building
Needs devkitARM + libctru, citro2d/citro3d, the 3DS portlibs (curl, mbedtls, zlib, libjpeg-turbo, libpng, freetype, bzip2), makerom (Project_CTR), bannertool and a CA bundle; the paths at the top of the `Makefile` can be given on the command line, e.g. with the `devkitpro/devkitarm` Docker image:

```
make FFMPEG=/path/ffmpeg-3ds MAKEROM=/path/makerom BANNERTOOL=/path/bannertool CABUNDLE=/etc/ssl/certs/ca-certificates.crt
```

With a recent devkitARM (GCC 15), ffmpeg 5.1 needs `-std=gnu11 -Wno-error=incompatible-pointer-types -Wno-error=int-conversion -Wno-error=implicit-function-declaration` added to its `--extra-cflags`.

ffmpeg 5.1 for the 3DS: copy `deps/ffmpeg/pbnet.c` into `libavformat/` of the ffmpeg source and run `deps/build-ffmpeg.sh` (adjust its paths). It adds a curl-backed http/https protocol (`pbnet`).

```
make            # build/Miruro3DS.cia and build/Miruro3DS.3dsx
make linux-test # host builds: scraper tests (build/t, build/th, build/ts), downloads (build/td <hls url> [maxq]), touch controls preview (build/tc -> build/ctrl.ppm)
make network-test # local HTTP tests for domain filtering, redirects, and mirror selection
```

The app ships a snapshot of HaGeZi's Multi LIGHT and Threat Intelligence Feeds Mini lists under GPL-3.0. `python3 dev/build-net-blocklist.py 3ds/net-blocklist.bin light-onlydomains.txt tif.mini-onlydomains.txt` rebuilds the bundled index from the two domain-only files. [Snapshot source](https://github.com/hagezi/dns-blocklists/tree/258cd769d544e093eb12107b028000d2a3f283ac/wildcard) · [License](./LICENSE)

## Layout
- `src/` app: `main3ds.c` (settings, history, playback, classic interface), `gui.c` (graphical interface), `gx.c` (drawing, system font), `img.c` (picture downloads and decoding), `dl.c` (downloads), `ctrl.c` (player touch controls), `ft.c` (TrueType text), scraper, network, subtitles, overlay; `js.c` reads the data miruro's pages embed
- `vp/` video player (ffmpeg demux, MVD video, GPU display with citro2d, NDSP audio, A/V sync)
- `3ds/` RSF, icon, banner, `fonts/` (Noto Sans SemiBold, SIL Open Font License)
- `test/` test and measurement scripts (fingerprint comparison against a PC decode)
- `dev/patches/` the scripted edits made during development (history only)

## Credits
- [ani3ds](https://github.com/affemitwaffe091/ani3ds) by affemitwaffe091, which Miruro3DS is based on
- [Noto Sans](https://notofonts.github.io) (SIL Open Font License 1.1, `3ds/fonts/OFL.txt`) for the subtitles and player controls
- [ani-cli](https://github.com/pystardust/ani-cli) for the scraping flow
- [FourthTube](https://github.com/erievs/FourthTube) for the MVD setup and RSF
- [Video player for 3DS](https://github.com/Core-2-Extreme/Video_player_for_3DS) (Core-2-Extreme) for the MVD output handling that makes H.264 with B-frames play smoothly, and the GPU display (full-size decode, scaled by the GPU)

## Disclaimer
Content comes from external sites that Miruro3DS is not affiliated with; use it at your own risk and according to your local laws. See the full [Disclaimer](./disclaimer.md).

## License
Miruro3DS is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version. See [LICENSE](LICENSE).

It builds on GPL-3.0 projects (ani-cli, FourthTube, Video player for 3DS), so changed versions and forks have to stay under the GPL too, with their source available.

The CIA includes these libraries under their own licenses:
- [FFmpeg](https://ffmpeg.org) 5.1 (LGPL 2.1 or later), built without GPL-only parts; `deps/` has the build script and the added `pbnet` protocol
- [libctru](https://github.com/devkitPro/libctru), [citro3d](https://github.com/devkitPro/citro3d), [citro2d](https://github.com/devkitPro/citro2d) (zlib License)
- [libjpeg-turbo](https://libjpeg-turbo.org) (IJG License, BSD-3-Clause, zlib License)
- [libpng](http://www.libpng.org/pub/png/libpng.html) (PNG Reference Library License v2)
- [curl](https://curl.se) (curl License)
- [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) (Apache 2.0)
- [zlib](https://zlib.net) (zlib License)
- [FreeType](https://freetype.org) (FreeType License), [bzip2](https://sourceware.org/bzip2/) (bzip2 License)
- the CA certificate bundle from [NetSurf](https://www.netsurf-browser.org), based on Mozilla's CA list (MPL 2.0)
