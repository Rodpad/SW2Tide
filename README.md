# SW2Tide
<p align="left"><img src="docs/icon.jpg" width="80" alt="SW2Tide icon">   </p>
<p></p>A native unofficial TIDAL music player for Nintendo Switch 2 homebrew. No browser and no
Widevine. Sign in with a QR code and stream lossless FLAC with your Tidal account.</p>

<img width="1920" height="1080" alt="photo-collage png (2)" src="https://github.com/user-attachments/assets/0794aad6-9c1d-4cca-aedb-22a2db41a094" /> <img width="1920" height="1080" alt="photo-collage png (1)" src="https://github.com/user-attachments/assets/8faef9bb-4ac0-4180-b9c7-081b7131a744" />

> **Unofficial.** SW2Tide is not made, endorsed or supported by TIDAL or
> Nintendo. It uses TIDAL's undocumented API (the same endpoints and device
> client used by open-source projects such as python-tidal and tiddl), which
> TIDAL can change or block at any time. You need your own paid TIDAL
> subscription. Use it at your own risk.

## Features

**Account**
- QR-code sign-in: scan with your phone, approve, done
- Log out and Switch user; settings and your queue are kept per TIDAL account

**Browse**
- Home with For you (Recently played, New releases, mixes and recommendations) and Explore (Genres and Moods)
- Your library: My Mixes & Radio, My Playlists, My Artists, My Albums, My Tracks, with sorting
- Search for artists, albums, tracks and playlists, with a filter by type
- Artist pages with top tracks and the artist's bio; album credits
- Play all and shuffle on albums and playlists

**Tracks, playlists and the queue**
- Options on any track or tile: Play next, Add to queue, Track radio, Go to artist or album, Like / Unlike, Add to playlist
- Like albums, playlists and artists, and the playing track from the now playing bar
- Playlist editing: create, rename and delete playlists; move tracks up or down, or remove them
- Queue screen: now playing, your queue and what plays next; play, reorder or remove items, or clear the queue
- The queue resumes where you left off next time you open the app

**Playback and sound**
- Lossless FLAC streaming
- Gapless playback and crossfade (gapless albums stay gapless)
- Volume normalisation using TIDAL's ReplayGain (track or album)
- Autoqueue: keeps playing related tracks for infinite play
- Shuffle, repeat and a sleep timer
- 15-band equaliser with presets and your own saved ones, set separately for handheld and docked; pre-gain adjusts itself so boosts never clip

**Lyrics and visualisers**
- Synced lyrics screen; tap a line to jump to it
- Visualisers: Bars, Orbit, Plasma, Warp, Wave, Aurora, Ripples, Terrain, Fireflies, Jellies and Comets, with optional synced lyrics over them and a "Now playing" card when the track changes
- Screensaver: a visualiser after a period of inactivity

**Look and controls**
- 17 colour themes
- Touch support, including flick scrolling
- Up to 4K output when docked; cover art cached on the SD card
- Controller shortcuts, remappable in Settings

**Updates**
- Checks GitHub for new versions at start, after sleep and every 30 minutes, and installs them from inside the app (0.8 and later)

## Install

1. Download `sw2tide.nro` from the [latest release](../../releases/latest).
2. Copy it to `/switch/sw2tide/sw2tide.nro` on the SD card.
3. Launch it from the homebrew menu and scan the QR code to sign in.

Audio output is 48 kHz / 16-bit.

## Controls

The d-pad, sticks and touch screen move around and select; A opens or plays, B goes back, and + exits. Controller shortcuts for playback, the player, the queue and sorting can be remapped in Settings > Controls.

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

- [Outfit](https://github.com/Outfitio/Outfit-Fonts) and [Inter](https://github.com/rsms/inter) fonts, SIL Open Font License 1.1 (`third_party/Outfit-OFL.txt`, `third_party/Inter-OFL.txt`)
- [stb_image / stb_truetype](https://github.com/nothings/stb), public domain / MIT
- [QR Code generator library](https://www.nayuki.io/page/qr-code-generator-library) by Project Nayuki, MIT
- FFmpeg (GPL v2 or later), dav1d (BSD 2-Clause), curl (curl licence), Jansson (MIT), zlib, bzip2, libnx / libounce (ISC), mimalloc (MIT)
- TIDAL endpoints and device clients as documented by python-tidal (tamland/python-tidal) and tiddl

TIDAL is a trademark of its owner; Switch 2 is a trademark of Nintendo.
