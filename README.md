<p align="center"><img src="docs/icon.jpg" width="160" alt="SW2Tide icon"></p>

# SW2Tide

A native TIDAL music player for Nintendo Switch 2 homebrew. No browser and no
Widevine: it signs in with a QR code, streams lossless FLAC, decodes it with
FFmpeg and plays it through the console's own audio output.

> **Unofficial.** SW2Tide is not made, endorsed or supported by TIDAL or
> Nintendo. It uses TIDAL's undocumented API (the same endpoints and device
> client used by open-source projects such as python-tidal and tiddl), which
> TIDAL can change or block at any time. You need your own paid TIDAL
> subscription. Use it at your own risk.

## Features

- QR-code sign-in (scan with your phone, approve, done); Switch User
- Your albums, playlists, tracks and artists, Recently played, sort (ZL)
- Search: artists, albums, tracks and playlists; artist pages with top tracks
- Hold A on a track or tile: Play next, Add to queue, Like / Unlike, Add to playlist
  (pick one of your playlists or make a new one)
- Like the playing track with the heart on the now playing bar and player
- Queue screen: now playing, your queue and what plays next; hold A to play, move up/down or remove, or clear the queue
- Lossless FLAC streaming, ReplayGain normalisation (track or album)
- Fullscreen player with shuffle and repeat
- 15-band EQ with saved presets; pre-gain adjusts itself so boosts never clip
- Visualisers: Bars, Orbit, Plasma, Warp, Wave (60 fps), with a "Now playing"
  card when the track changes
- 17 colour themes, remappable controls, cover art cached on the SD card
- Up to 4K docked output

## Install

1. Download `sw2tide.nro` from the [latest release](../../releases/latest).
2. Copy it to `/switch/sw2tide/sw2tide.nro` on the SD card.
3. Launch it from the homebrew menu and scan the QR code to sign in.

Audio output is 48 kHz / 16-bit.

## Controls

| Button | Action |
|---|---|
| D-pad / stick / touch | move, select |
| A | open / play (hold A on a track or tile for Play next, queue, like, playlist) |
| B | back |
| Y | play / pause |
| L / R | previous / next track |
| X | jump to the now playing bar (like, queue, visualisers) |
| ZL | sort |
| Minus | player, then visualiser |
| + | exit |

Most shortcuts can be remapped in Settings > Controls.

## Build

Needs devkitPro with ounce-devkit (libounce) and the usual portlibs
(FFmpeg, curl, jansson).

    export DEVKITPRO=/opt/devkitpro
    make

`make SW1=1` builds against plain libnx; that is only useful as a compile check.

## Developer test harness

The app runs a small dev server (port 28300) and announces itself on UDP 28301.
`tools/devbridge.py`, run on a computer on the same network, watches `devq/*.cmd`,
builds, hot-loads new builds into the running app (no Netloader), presses
buttons, types search text, takes screenshots and collects the log into
`devout/`. See the top of `tools/devbridge.py` and `source/harness.h`.

## Licence

SW2Tide is free software, distributed under the GNU General Public License, version 2 or (at your option) any later version. See `LICENSE`. The GPL applies because the app links FFmpeg, which is built with `--enable-gpl`.

## Credits and licences

- [Inter](https://github.com/rsms/inter) font, SIL Open Font License 1.1 (`third_party/Inter-OFL.txt`)
- [stb_image / stb_truetype](https://github.com/nothings/stb), public domain / MIT
- [QR Code generator library](https://www.nayuki.io/page/qr-code-generator-library) by Project Nayuki, MIT
- FFmpeg (GPL v2 or later), dav1d (BSD 2-Clause), curl (curl licence), Jansson (MIT), zlib, bzip2, libnx / libounce (ISC), mimalloc (MIT)
- TIDAL endpoints and device clients as documented by python-tidal (tamland/python-tidal) and tiddl

TIDAL is a trademark of its owner; Switch 2 is a trademark of Nintendo.
