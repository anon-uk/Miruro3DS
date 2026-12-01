Miruro3DS: stream and download anime on the **New 3DS** / New 2DS XL. Based on [ani3ds](https://github.com/affemitwaffe091/ani3ds) 0.3.0.

**Install:** in FBI, **Remote Install → Scan QR Code** with the code below, or put `Miruro3DS.cia` on the SD card and install it with FBI (a `.3dsx` cannot use the hardware video decoder). It installs next to ani3ds; your ani3ds history and settings are copied over on the first start.

![FBI QR code: latest Miruro3DS.cia](https://raw.githubusercontent.com/anon-uk/Miruro3DS/claude/dreamy-hamilton-0avb2k/3ds/fbi-qr.png)

### New in 0.4.7
- **HOME Menu return.** Playback resumes directly after leaving the HOME Menu. The player seeks to the saved position before starting its playback threads.
- **Playback exit.** The player waits for pending GPU draws before freeing their buffers and cancels pending subtitle requests when playback ends. The log now shows the first frame submission and the stages of player shutdown.

### New in 0.4.6
- **Dub audio selection.** Dub mode prefers English when a stream offers multiple audio tracks, including for new offline downloads. An existing download that contains only Japanese audio needs to be downloaded again in Dub mode.
- **HOME Menu resume.** The player releases the video and audio hardware before entering the HOME Menu. Returning to the app reopens the episode near where you left off.

### New in 0.4.5
- **Faster mirror selection.** Checks up to two streaming mirrors at a time and moves on as soon as one reaches the requested quality. Subtitle preferences and the maximum playback quality still apply.
- **Background network filtering.** Blocks requests and redirects to known ad, tracker, phishing, and malware domains using a bundled HaGeZi blocklist. It filters Miruro3DS traffic by domain, so ads on the same host as an allowed video can still play.

### New in 0.4.4
- **Faster HTTPS connections:** puts `X25519` and `P-256` first in mbedTLS's elliptic curve list instead of the slow default `secp521r1`, cutting TLS handshake time on the 3DS CPU, and keeps DNS lookups cached for 30 minutes
- **Much faster server selection:** lowers mirror probe timeouts (5 s connect / 10 s total) so dead or stalled servers fail over quickly, and remembers the last working provider/server to try first on future episodes
- **Prefetching before you press Play:** caches Episode 1's streams directly from the anime page, prefetches the highlighted episode's server list and HLS master playlist in the background while browsing an anime, and prefetches the next episode near the end of playback
- **Faster video start:** overlaps variant and audio HLS playlist fetches, automatically prefetches segment 0 on the warm connection as soon as the playlist arrives, and skips FFmpeg's slow software FPS frame-probing pass (`fps_probe_size = 0`) with tighter HLS probe limits

### New in 0.4.3
- **Much faster downloads and streams:** raises the 3DS TCP receive buffer from 8 KiB to 48 KiB (and curl buffers to 128 KiB), eliminates the 1-second `poll()` connect stall on new connections and redirects, and uses a thread-safe per-host keep-alive connection pool
- **Smoother HLS streaming:** prefetches the next video and audio segments in the background while the current segment plays, uses right-sized per-stream ring buffers, and prioritizes network threads above demuxing
- **Faster episode downloads & responsiveness:** keeps the system core free for Wi-Fi and SD card I/O instead of borrowing it for downloads, reuses the cached master playlist and per-worker write buffers, pauses downloads while opening episodes, and yields to page loads

### New in 0.4.2
- **Continue where you stopped:** an unfinished episode opens at the spot you left it, also after closing the app; the play button shows "Resume … at m:ss"
- **In-app updates:** new releases are found at start; **Settings → Updates** installs them (then restart the app). Auto-check can be turned off
- **Streams open faster:** servers are checked at the same time, the playlist is not fetched twice, and subtitles load while the video opens
- **Battery** icon and percentage in the player and next to the Wi-Fi indicator on the top screen
- **Downloads:** speed shown in the Downloads tab; connections are kept open between parts, larger SD card writes, Normal power mode also uses part of the system core; HTTPS prefers ChaCha20 (cheaper than AES on the 3DS CPU)

### New in 0.4.1
- **Faster downloads:** parts of an episode download in parallel. **Settings → Segments at once** (1–9, default 4)
- **Settings → Download power:** *Normal* uses two CPU cores for speed, *Eco* one core to save battery
- The Downloads tab no longer redraws constantly (that slowed downloads down)
- The settings list scrolls

### New in 0.4.0
- **Subtitles in a proper font:** Noto Sans SemiBold with a soft outline, full UTF-8 (accents, dashes, quotes), sharp in 800 px mode; size 75–200 %
- **Touch player controls** on the bottom screen: seek bar (tap or drag), stop, −10 s / +10 s, play / pause, next episode, subtitles, text size, volume, top screen width
- **Downloads for offline viewing:** on an anime's page press X: A this episode, Y every episode to the end of the series. Downloads tab: A play (no Wi-Fi needed), Y delete, A retries failed ones. Downloads pause during playback, resume after restarts and wait for Wi-Fi
- **Settings → Download quality:** 360p / 480p / 720p, separate from the streaming quality
- Rebranded as Miruro3DS (own title ID, files in `sdmc:/3ds/Miruro3DS/`)

### Note
This release is compile-tested; it has not yet been tried on hardware. Please report problems with `sdmc:/3ds/Miruro3DS/log.txt` attached (stream links in it are shortened).
